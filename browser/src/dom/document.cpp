#include "toy/dom/document.hpp"

#include <algorithm>
#include <sstream>
#include <unordered_set>

#include "toy/util/string.hpp"

namespace toy::dom {

namespace {

void append_escaped_text(std::string& out, std::string_view text) {
    for (char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default: out.push_back(c); break;
        }
    }
}

void append_escaped_attr(std::string& out, std::string_view value) {
    for (char c : value) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '"': out += "&quot;"; break;
            case '<': out += "&lt;"; break;
            default: out.push_back(c); break;
        }
    }
}

bool is_void_tag(std::string_view tag) {
    // WHATWG HTML §13.1.2 void elements.
    static constexpr std::string_view kVoid[] = {
        "area", "base", "br", "col", "embed", "hr", "img",
        "input", "link", "meta", "param", "source", "track", "wbr"};
    return std::find(std::begin(kVoid), std::end(kVoid), tag) != std::end(kVoid);
}

bool is_raw_text_tag(std::string_view tag) {
    return tag == "style" || tag == "script";
}

}  // namespace

ChildIterator& ChildIterator::operator++() {
    current_ = current_ ? doc_->node(current_).next_sibling : kNullNode;
    return *this;
}

DescendantIterator& DescendantIterator::operator++() {
    if (!current_) return *this;
    const Node& n = doc_->node(current_);
    if (n.first_child) {
        current_ = n.first_child;
        return *this;
    }
    NodeId cursor = current_;
    while (cursor && cursor != root_) {
        const Node& c = doc_->node(cursor);
        if (c.next_sibling) {
            current_ = c.next_sibling;
            return *this;
        }
        cursor = c.parent;
    }
    current_ = kNullNode;
    return *this;
}

Document::Document() {
    // Slot 0 is a permanent tombstone so NodeId{0, 0} is always null/invalid.
    slots_.push_back(Node{});
    root_index_ = allocate(DocumentData{}).index;
}

NodeId Document::allocate(NodeData data) {
    if (allocated_count_ >= kDefaultMaxNodes) {
        throw std::length_error("DOM node budget exceeded (kDefaultMaxNodes)");
    }
    uint32_t index;
    if (!free_list_.empty()) {
        index = free_list_.back();
        free_list_.pop_back();
        const uint32_t gen = slots_[index].generation;  // already bumped on destroy()
        slots_[index] = Node{};
        slots_[index].generation = gen == 0 ? 1 : gen;
    } else {
        index = static_cast<uint32_t>(slots_.size());
        slots_.push_back(Node{});
    }
    ++allocated_count_;
    slots_[index].alive = true;
    slots_[index].data = std::move(data);
    return make_id(index);
}

NodeId Document::create_element(std::string_view tag_name) {
    ElementData el;
    el.tag_name = util::to_ascii_lower(util::trim_ascii_whitespace(tag_name));
    if (el.tag_name.empty()) {
        throw std::invalid_argument("Element tag name must not be empty");
    }
    return allocate(std::move(el));
}

NodeId Document::create_text(std::string_view text) {
    return allocate(TextData{std::string(text)});
}

NodeId Document::create_comment(std::string_view text) {
    return allocate(CommentData{std::string(text)});
}

bool Document::is_valid(NodeId id) const {
    return id.index != 0 && id.index < slots_.size() && slots_[id.index].alive &&
           slots_[id.index].generation == id.generation;
}

const Node* Document::get(NodeId id) const {
    return is_valid(id) ? &slots_[id.index] : nullptr;
}

Node* Document::get(NodeId id) {
    return is_valid(id) ? &slots_[id.index] : nullptr;
}

const Node& Document::node(NodeId id) const {
    const Node* n = get(id);
    if (!n) throw std::invalid_argument("Access to null or stale NodeId");
    return *n;
}

Node& Document::node(NodeId id) {
    Node* n = get(id);
    if (!n) throw std::invalid_argument("Access to null or stale NodeId");
    return *n;
}

const ElementData* Document::as_element(NodeId id) const {
    const Node* n = get(id);
    return n ? std::get_if<ElementData>(&n->data) : nullptr;
}

ElementData* Document::as_element(NodeId id) {
    Node* n = get(id);
    return n ? std::get_if<ElementData>(&n->data) : nullptr;
}

const TextData* Document::as_text(NodeId id) const {
    const Node* n = get(id);
    return n ? std::get_if<TextData>(&n->data) : nullptr;
}

TextData* Document::as_text(NodeId id) {
    Node* n = get(id);
    return n ? std::get_if<TextData>(&n->data) : nullptr;
}

std::string_view Document::tag_name(NodeId id) const {
    const auto* el = as_element(id);
    return el ? std::string_view(el->tag_name) : std::string_view{};
}

void Document::assert_can_insert(NodeId parent, NodeId child) const {
    const Node& p = node(parent);
    const Node& c = node(child);
    if (p.is_text() || p.is_comment()) {
        throw std::invalid_argument("Cannot insert children into Text/Comment nodes");
    }
    if (c.is_document()) {
        throw std::invalid_argument("Cannot insert a Document node into the tree");
    }
    if (parent == child) {
        throw std::invalid_argument("DOM insertion would create a self cycle");
    }
    // Fast path: a detached singleton cannot contain any other node.
    if (!c.parent && !c.first_child) return;
    // An ancestor always has strictly smaller depth; attached nodes keep exact depth.
    if (c.depth < p.depth && is_ancestor(child, parent)) {
        throw std::invalid_argument("DOM insertion would create an ancestor cycle");
    }
}

void Document::set_subtree_depth(NodeId root_id, uint32_t base_depth) {
    Node& r = node(root_id);
    r.depth = base_depth;
    if (!r.first_child) return;
    for (NodeId id : descendants(root_id, /*include_root=*/false)) {
        Node& n = node(id);
        n.depth = n.parent.index == root_id.index ? base_depth + 1 : node(n.parent).depth + 1;
    }
}

void Document::detach(NodeId child) {
    Node& c = node(child);
    const NodeId parent_id = c.parent;
    if (!parent_id) {
        c.prev_sibling = kNullNode;
        c.next_sibling = kNullNode;
        return;
    }
    Node& p = node(parent_id);
    if (c.prev_sibling) {
        node(c.prev_sibling).next_sibling = c.next_sibling;
    } else {
        p.first_child = c.next_sibling;
    }
    if (c.next_sibling) {
        node(c.next_sibling).prev_sibling = c.prev_sibling;
    } else {
        p.last_child = c.prev_sibling;
    }
    c.parent = kNullNode;
    c.prev_sibling = kNullNode;
    c.next_sibling = kNullNode;
}

void Document::append_child(NodeId parent_id, NodeId child) {
    assert_can_insert(parent_id, child);
    detach(child);
    Node& p = node(parent_id);
    Node& c = node(child);
    c.parent = parent_id;
    c.prev_sibling = p.last_child;
    c.next_sibling = kNullNode;
    if (p.last_child) {
        node(p.last_child).next_sibling = child;
    } else {
        p.first_child = child;
    }
    p.last_child = child;
    set_subtree_depth(child, p.depth + 1);
    mark_dirty(parent_id, DirtyFlags::kAll);
}

void Document::insert_before(NodeId parent_id, NodeId child, NodeId reference) {
    if (!reference) {
        append_child(parent_id, child);
        return;
    }
    assert_can_insert(parent_id, child);
    const Node& ref = node(reference);
    if (ref.parent != parent_id) {
        throw std::invalid_argument("insert_before reference node is not a child of parent");
    }
    if (child == reference) return;

    detach(child);
    // Re-read reference links after detach in case `child` was its neighbor.
    const NodeId prev = node(reference).prev_sibling;
    Node& p = node(parent_id);
    Node& c = node(child);
    Node& r = node(reference);
    c.parent = parent_id;
    c.prev_sibling = prev;
    c.next_sibling = reference;
    r.prev_sibling = child;
    if (prev) {
        node(prev).next_sibling = child;
    } else {
        p.first_child = child;
    }
    set_subtree_depth(child, p.depth + 1);
    mark_dirty(parent_id, DirtyFlags::kAll);
}

NodeId Document::remove_child(NodeId parent_id, NodeId child) {
    const Node& c = node(child);
    if (c.parent != parent_id) {
        throw std::invalid_argument("remove_child: node is not a child of parent");
    }
    mark_dirty(parent_id, DirtyFlags::kAll);
    detach(child);
    return child;
}

void Document::destroy(NodeId id) {
    if (!id) return;
    if (id.index == root_index_) {
        throw std::invalid_argument("Cannot destroy the Document root");
    }
    const NodeId old_parent = node(id).parent;  // validates handle
    if (old_parent) mark_dirty(old_parent, DirtyFlags::kAll);
    detach(id);

    // Iterative subtree free without recursion (safe on very deep trees).
    std::vector<uint32_t> stack;
    stack.push_back(id.index);
    while (!stack.empty()) {
        const uint32_t idx = stack.back();
        stack.pop_back();
        Node& n = slots_[idx];
        if (!n.alive) continue;
        for (uint32_t c = n.first_child.index; c != 0; c = slots_[c].next_sibling.index) {
            stack.push_back(c);
        }
        n.alive = false;
        n.generation = (n.generation + 1 == 0) ? 1 : n.generation + 1;
        n.parent = kNullNode;
        n.first_child = kNullNode;
        n.last_child = kNullNode;
        n.prev_sibling = kNullNode;
        n.next_sibling = kNullNode;
        n.data = DocumentData{};
        free_list_.push_back(idx);
        --allocated_count_;
    }
}

bool Document::is_ancestor(NodeId ancestor, NodeId descendant) const {
    if (!is_valid(ancestor) || !is_valid(descendant)) return false;
    NodeId cursor = descendant;
    while (cursor) {
        if (cursor == ancestor) return true;
        cursor = node(cursor).parent;
    }
    return false;
}

size_t Document::child_count(NodeId parent_id) const {
    size_t count = 0;
    for ([[maybe_unused]] NodeId c : children(parent_id)) ++count;
    return count;
}

NodeId Document::first_child(NodeId id) const { return id ? node(id).first_child : kNullNode; }
NodeId Document::last_child(NodeId id) const { return id ? node(id).last_child : kNullNode; }
NodeId Document::parent(NodeId id) const { return id ? node(id).parent : kNullNode; }
NodeId Document::next_sibling(NodeId id) const { return id ? node(id).next_sibling : kNullNode; }
NodeId Document::prev_sibling(NodeId id) const { return id ? node(id).prev_sibling : kNullNode; }

size_t Document::depth(NodeId id) const {
    size_t d = 0;
    NodeId cursor = id ? node(id).parent : kNullNode;
    while (cursor) {
        ++d;
        cursor = node(cursor).parent;
    }
    return d;
}

ChildRange Document::children(NodeId parent_id) const {
    return ChildRange(this, first_child(parent_id));
}

DescendantRange Document::descendants(NodeId root_id, bool include_root) const {
    const NodeId r = root_id ? root_id : root();
    return DescendantRange(this, r, include_root ? r : first_child(r));
}

void ElementData::rebuild_selector_caches() {
    id_cache.clear();
    class_cache.clear();
    class_spans.clear();
    has_id_attr = false;
    has_class_attr = false;
    for (const auto& attr : attributes) {
        if (attr.name == "id") {
            id_cache = attr.value;
            has_id_attr = true;
        } else if (attr.name == "class") {
            class_cache = attr.value;
            has_class_attr = true;
        }
    }
    size_t i = 0;
    auto is_ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
    };
    while (i < class_cache.size()) {
        while (i < class_cache.size() && is_ws(class_cache[i])) ++i;
        const size_t start = i;
        while (i < class_cache.size() && !is_ws(class_cache[i])) ++i;
        if (i > start) {
            // `class="dup dup"` is one DOMTokenList entry: deduplicate spans so RuleSet
            // visits each class bucket at most once per element (class_cache stays verbatim
            // for get_attribute("class")). Typical class count is 1-3 -> linear span check.
            const std::string_view tok(class_cache.data() + start, i - start);
            bool seen = false;
            for (const auto& [off, len] : class_spans) {
                if (std::string_view(class_cache.data() + off, len) == tok) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                class_spans.emplace_back(static_cast<uint32_t>(start),
                                         static_cast<uint32_t>(i - start));
            }
        }
    }
}

std::optional<std::string_view> Document::get_attribute(NodeId id, std::string_view name) const {
    const auto* el = as_element(id);
    if (!el) return std::nullopt;
    if (name == "id") {
        if (el->has_id_attr) return std::string_view(el->id_cache);
        return std::nullopt;
    }
    if (name == "class") {
        if (el->has_class_attr) return std::string_view(el->class_cache);
        return std::nullopt;
    }
    for (const auto& attr : el->attributes) {
        if (util::ascii_iequals(attr.name, name)) return attr.value;
    }
    return std::nullopt;
}

bool Document::has_attribute(NodeId id, std::string_view name) const {
    return get_attribute(id, name).has_value();
}

void Document::set_attribute(NodeId id, std::string_view name, std::string_view value) {
    auto* el = as_element(id);
    if (!el) throw std::invalid_argument("set_attribute on non-element node");
    const std::string lowered = util::to_ascii_lower(util::trim_ascii_whitespace(name));
    if (lowered.empty()) throw std::invalid_argument("Attribute name must not be empty");
    const bool selector_attr = lowered == "id" || lowered == "class";
    for (auto& attr : el->attributes) {
        if (attr.name == lowered) {
            attr.value = value;
            if (selector_attr) el->rebuild_selector_caches();
            mark_dirty(id, DirtyFlags::kAll);
            return;
        }
    }
    el->attributes.push_back({lowered, std::string(value)});
    if (selector_attr) el->rebuild_selector_caches();
    mark_dirty(id, DirtyFlags::kAll);
}

void Document::remove_attribute(NodeId id, std::string_view name) {
    auto* el = as_element(id);
    if (!el) return;
    const std::string lowered = util::to_ascii_lower(name);
    auto& attrs = el->attributes;
    const auto old_size = attrs.size();
    attrs.erase(std::remove_if(attrs.begin(), attrs.end(),
                               [&](const Attribute& a) { return a.name == lowered; }),
                attrs.end());
    if (attrs.size() != old_size) {
        if (lowered == "id" || lowered == "class") el->rebuild_selector_caches();
        mark_dirty(id, DirtyFlags::kAll);
    }
}

std::string_view Document::element_id(NodeId id) const {
    const auto* el = as_element(id);
    return el ? std::string_view(el->id_cache) : std::string_view{};
}

bool Document::has_class(NodeId id, std::string_view class_name) const {
    if (class_name.empty()) return false;
    const auto* el = as_element(id);
    if (!el) return false;
    const std::string_view cache(el->class_cache);
    for (const auto& [off, len] : el->class_spans) {
        if (len == class_name.size() && cache.substr(off, len) == class_name) return true;
    }
    return false;
}

std::string Document::text_content(NodeId id) const {
    if (!id) return {};
    const Node& n = node(id);
    if (n.is_comment()) return {};
    if (const auto* t = as_text(id)) return t->data;
    std::string out;
    for (NodeId desc : descendants(id, /*include_root=*/false)) {
        if (const auto* t = as_text(desc)) out += t->data;
    }
    return out;
}

void Document::set_text_content(NodeId id, std::string_view text) {
    Node& n = node(id);
    if (auto* t = std::get_if<TextData>(&n.data)) {
        t->data = text;
        mark_dirty(id, DirtyFlags::kAll);
        return;
    }
    if (auto* c = std::get_if<CommentData>(&n.data)) {
        (void)c;
        return;
    }
    while (n.first_child) {
        destroy(n.first_child);
    }
    if (!text.empty()) {
        append_child(id, create_text(text));
    }
    mark_dirty(id, DirtyFlags::kAll);
}

void Document::mark_dirty(NodeId id, DirtyFlags flags) {
    ++mutation_epoch_;
    NodeId cursor = id;
    while (cursor) {
        Node& n = node(cursor);
        // Early exit: if this ancestor already carries all requested flags,
        // every ancestor above it already received them too (monotonic until clean).
        if ((n.dirty & flags) == flags) break;
        n.dirty = n.dirty | flags;
        cursor = n.parent;
    }
}

std::string Document::to_debug_tree(NodeId root_id) const {
    if (!root_id) root_id = root();
    std::ostringstream os;
    for (NodeId id : descendants(root_id, true)) {
        const Node& n = node(id);
        const size_t d = depth(id) - depth(root_id);
        os << std::string(d * 2, ' ');
        if (n.is_document()) {
            os << "#document";
        } else if (const auto* el = as_element(id)) {
            os << "<" << el->tag_name;
            for (const auto& a : el->attributes) {
                os << " " << a.name << "=\"" << a.value << "\"";
            }
            os << ">";
        } else if (const auto* t = as_text(id)) {
            os << "#text \"" << t->data << "\"";
        } else if (const auto* c = std::get_if<CommentData>(&n.data)) {
            os << "<!--" << c->data << "-->";
        }
        os << "\n";
    }
    return os.str();
}

std::string Document::serialize_html(NodeId root_id) const {
    if (!root_id) root_id = root();
    std::string out;
    struct Frame {
        NodeId id;
        bool exiting;
    };
    std::vector<Frame> stack;
    if (node(root_id).is_document()) {
        for (NodeId c : children(root_id)) stack.push_back({c, false});
        std::reverse(stack.begin(), stack.end());
    } else {
        stack.push_back({root_id, false});
    }
    while (!stack.empty()) {
        const Frame f = stack.back();
        stack.pop_back();
        if (f.exiting) {
            const std::string_view tag = tag_name(f.id);
            if (!is_void_tag(tag)) out += "</" + std::string(tag) + ">";
            continue;
        }
        const Node& n = node(f.id);
        if (const auto* el = as_element(f.id)) {
            out += "<" + el->tag_name;
            for (const auto& a : el->attributes) {
                out += " " + a.name + "=\"";
                append_escaped_attr(out, a.value);
                out += "\"";
            }
            out += ">";
            if (!is_void_tag(el->tag_name)) stack.push_back({f.id, true});
        } else if (const auto* t = as_text(f.id)) {
            const NodeId p = n.parent;
            if (p && is_raw_text_tag(tag_name(p))) {
                out += t->data;
            } else {
                append_escaped_text(out, t->data);
            }
        } else if (const auto* c = std::get_if<CommentData>(&n.data)) {
            out += "<!--" + c->data + "-->";
        }
        std::vector<NodeId> kids;
        for (NodeId c : children(f.id)) kids.push_back(c);
        for (auto it = kids.rbegin(); it != kids.rend(); ++it) stack.push_back({*it, false});
    }
    return out;
}

std::string Document::validate(NodeId root_id) const {
    if (!root_id) root_id = root();
    if (!is_valid(root_id)) return "invalid root handle";

    size_t visited = 0;
    for (NodeId id : descendants(root_id, true)) {
        if (++visited > allocated_count_ + 1) return "cycle detected during traversal";
        const Node& n = node(id);
        if (n.first_child && node(n.first_child).prev_sibling != kNullNode) {
            return "first_child has non-null prev_sibling";
        }
        if (n.last_child && node(n.last_child).next_sibling != kNullNode) {
            return "last_child has non-null next_sibling";
        }
        if (!n.first_child != !n.last_child) {
            return "first_child/last_child emptiness mismatch";
        }
        NodeId prev = kNullNode;
        for (NodeId c : children(id)) {
            const Node& cn = node(c);
            if (cn.parent != id) return "child.parent does not match container";
            if (cn.prev_sibling != prev) return "broken prev_sibling chain";
            if (prev && node(prev).next_sibling != c) return "broken next_sibling chain";
            prev = c;
        }
        if (prev != n.last_child) return "last_child does not match sibling walk";
    }
    return {};
}

}  // namespace toy::dom

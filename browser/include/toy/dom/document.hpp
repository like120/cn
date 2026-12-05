// Phase 1 — DOM core.
//
// Design: generational arena (like Servo/WebKit node arenas).
// Nodes live in a flat vector inside Document and refer to each other through
// 8-byte NodeId{index, generation} handles. Benefits:
//   * O(1) lookup, no reference cycles (unlike shared_ptr parent/child graphs)
//   * Stable handles across tree mutations; JS bindings can hold NodeId safely
//   * Stale handle detection via generation counters on slot reuse
//
// Simplified DOM assumptions (DOM Standard / MDN):
//   * Supported node kinds: Document, Element, Text, Comment.
//   * Element tag/attribute names are stored ASCII-lowercased (HTML documents).
//   * textContent concatenates descendant Text nodes (comments excluded).
#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace toy::dom {

struct NodeId {
    uint32_t index = 0;
    uint32_t generation = 0;

    constexpr bool is_null() const { return index == 0; }
    constexpr explicit operator bool() const { return !is_null(); }
    constexpr bool operator==(const NodeId&) const = default;
};

inline constexpr NodeId kNullNode{};

struct Attribute {
    std::string name;
    std::string value;
    bool operator==(const Attribute&) const = default;
};

struct DocumentData {
    bool operator==(const DocumentData&) const = default;
};

struct ElementData {
    std::string tag_name;                 // ASCII-lowercased local name
    std::vector<Attribute> attributes;    // insertion-ordered

    // Derived O(1) selector caches, maintained by Document::set/remove_attribute.
    // `class_spans` holds [offset, length] slices into `class_cache` (no per-token strings).
    std::string id_cache;
    std::string class_cache;
    std::vector<std::pair<uint32_t, uint32_t>> class_spans;
    bool has_id_attr = false;
    bool has_class_attr = false;

    bool operator==(const ElementData& o) const {
        return tag_name == o.tag_name && attributes == o.attributes;
    }
    void rebuild_selector_caches();

    template <typename Fn>
    void for_each_class(Fn&& fn) const {
        for (const auto& [off, len] : class_spans) {
            fn(std::string_view(class_cache).substr(off, len));
        }
    }
};

struct TextData {
    std::string data;
    bool operator==(const TextData&) const = default;
};

struct CommentData {
    std::string data;
    bool operator==(const CommentData&) const = default;
};

using NodeData = std::variant<DocumentData, ElementData, TextData, CommentData>;

// Subtree invalidation flags (wired to the render pipeline in Phase 8).
enum class DirtyFlags : uint8_t {
    kNone = 0,
    kStyle = 1 << 0,
    kLayout = 1 << 1,
    kPaint = 1 << 2,
    kAll = kStyle | kLayout | kPaint,
};

constexpr DirtyFlags operator|(DirtyFlags a, DirtyFlags b) {
    return static_cast<DirtyFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
constexpr DirtyFlags operator&(DirtyFlags a, DirtyFlags b) {
    return static_cast<DirtyFlags>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}

struct Node {
    NodeId parent = kNullNode;
    NodeId first_child = kNullNode;
    NodeId last_child = kNullNode;
    NodeId prev_sibling = kNullNode;
    NodeId next_sibling = kNullNode;
    uint32_t generation = 1;
    uint32_t depth = 0;  // exact for attached nodes; updated on insertion
    bool alive = false;
    DirtyFlags dirty = DirtyFlags::kAll;
    NodeData data = DocumentData{};

    bool is_document() const { return std::holds_alternative<DocumentData>(data); }
    bool is_element() const { return std::holds_alternative<ElementData>(data); }
    bool is_text() const { return std::holds_alternative<TextData>(data); }
    bool is_comment() const { return std::holds_alternative<CommentData>(data); }
};

// Forward iterator over direct children (intrusive next_sibling chain).
class ChildIterator {
public:
    ChildIterator(const class Document* doc, NodeId current) : doc_(doc), current_(current) {}
    NodeId operator*() const { return current_; }
    ChildIterator& operator++();
    bool operator!=(const ChildIterator& other) const { return current_ != other.current_; }
    bool operator==(const ChildIterator& other) const { return current_ == other.current_; }

private:
    const class Document* doc_;
    NodeId current_;
};

class ChildRange {
public:
    ChildRange(const class Document* doc, NodeId first) : doc_(doc), first_(first) {}
    ChildIterator begin() const { return ChildIterator(doc_, first_); }
    ChildIterator end() const { return ChildIterator(doc_, kNullNode); }

private:
    const class Document* doc_;
    NodeId first_;
};

// Non-recursive pre-order traversal over [root, root's subtree).
class DescendantIterator {
public:
    DescendantIterator(const class Document* doc, NodeId root, NodeId current)
        : doc_(doc), root_(root), current_(current) {}
    NodeId operator*() const { return current_; }
    DescendantIterator& operator++();
    bool operator!=(const DescendantIterator& other) const { return current_ != other.current_; }
    bool operator==(const DescendantIterator& other) const { return current_ == other.current_; }

private:
    const class Document* doc_;
    NodeId root_;
    NodeId current_;
};

class DescendantRange {
public:
    DescendantRange(const class Document* doc, NodeId root, NodeId first) : doc_(doc), root_(root), first_(first) {}
    DescendantIterator begin() const { return DescendantIterator(doc_, root_, first_); }
    DescendantIterator end() const { return DescendantIterator(doc_, root_, kNullNode); }

private:
    const class Document* doc_;
    NodeId root_;
    NodeId first_;
};

class Document {
public:
    static constexpr size_t kDefaultMaxNodes = 2'000'000;

    Document();
    NodeId root() const { return NodeId{root_index_, slot_generation(root_index_)}; }

    // Node creation. Tag and attribute names are normalized to ASCII lowercase.
    NodeId create_element(std::string_view tag_name);
    NodeId create_text(std::string_view text);
    NodeId create_comment(std::string_view text);

    bool is_valid(NodeId id) const;
    const Node* get(NodeId id) const;
    Node* get(NodeId id);
    const Node& node(NodeId id) const;
    Node& node(NodeId id);

    const ElementData* as_element(NodeId id) const;
    ElementData* as_element(NodeId id);
    const TextData* as_text(NodeId id) const;
    TextData* as_text(NodeId id);
    std::string_view tag_name(NodeId id) const;

    // Tree mutations. Automatically detach `child` from any previous parent.
    // Throws std::invalid_argument if the operation would introduce a cycle,
    // insert a Document node, or insert into a non-container (Text/Comment).
    void append_child(NodeId parent, NodeId child);
    void insert_before(NodeId parent, NodeId child, NodeId reference);
    NodeId remove_child(NodeId parent, NodeId child);  // detaches; node stays allocated
    void destroy(NodeId id);                           // detaches + frees entire subtree (iterative)

    bool is_ancestor(NodeId ancestor, NodeId descendant) const;  // inclusive
    size_t child_count(NodeId parent) const;
    NodeId first_child(NodeId id) const;
    NodeId last_child(NodeId id) const;
    NodeId parent(NodeId id) const;
    NodeId next_sibling(NodeId id) const;
    NodeId prev_sibling(NodeId id) const;
    size_t depth(NodeId id) const;

    ChildRange children(NodeId parent) const;
    DescendantRange descendants(NodeId root, bool include_root = true) const;

    // Element attribute helpers (no-ops / nullopt on non-elements).
    std::optional<std::string_view> get_attribute(NodeId id, std::string_view name) const;
    bool has_attribute(NodeId id, std::string_view name) const;
    void set_attribute(NodeId id, std::string_view name, std::string_view value);
    void remove_attribute(NodeId id, std::string_view name);
    std::string_view element_id(NodeId id) const;
    bool has_class(NodeId id, std::string_view class_name) const;
    template <typename Fn>
    void for_each_class(NodeId id, Fn&& fn) const {
        if (const auto* el = as_element(id)) el->for_each_class(std::forward<Fn>(fn));
    }

    // DOM Standard textContent semantics (Text only; comments ignored).
    std::string text_content(NodeId id) const;
    void set_text_content(NodeId id, std::string_view text);

    // Invalidation propagation up the ancestor chain.
    void mark_dirty(NodeId id, DirtyFlags flags);

    // Debug / inspection serializers.
    std::string to_debug_tree(NodeId root_id = kNullNode) const;
    std::string serialize_html(NodeId root_id) const;

    // Structural invariant check — used by unit tests and fuzz-like inputs.
    // Returns empty string when valid, otherwise a human-readable violation.
    std::string validate(NodeId root_id = kNullNode) const;

    size_t allocated_node_count() const { return allocated_count_; }
    // Monotonic counter bumped on EVERY mark_dirty call (even when flags already set),
    // allowing embedders to detect direct C++ mutations that bypassed JS bindings.
    uint64_t mutation_epoch() const { return mutation_epoch_; }

private:
    NodeId make_id(uint32_t index) const { return NodeId{index, slots_[index].generation}; }
    uint32_t slot_generation(uint32_t index) const { return slots_[index].generation; }
    NodeId allocate(NodeData data);
    NodeId from_index(uint32_t index) const { return index == 0 ? kNullNode : make_id(index); }
    void detach(NodeId child);
    void assert_can_insert(NodeId parent, NodeId child) const;
    void set_subtree_depth(NodeId root_id, uint32_t base_depth);

    std::vector<Node> slots_;
    std::vector<uint32_t> free_list_;
    uint32_t root_index_ = 0;
    size_t allocated_count_ = 0;
    uint64_t mutation_epoch_ = 0;
};

}  // namespace toy::dom

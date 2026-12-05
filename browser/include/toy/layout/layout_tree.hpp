// Phase 5 — Layout Tree & box tree construction (CSS 2.2 §8–§10).
#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <unordered_map>
#include <string>
#include <string_view>
#include <vector>

#include "toy/layout/text_measurer.hpp"
#include "toy/style/style_tree.hpp"

namespace toy::layout {

using LayoutBoxId = uint32_t;
inline constexpr LayoutBoxId kNullBox = 0;

struct Rect {
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;

    double right() const { return x + width; }
    double bottom() const { return y + height; }
    bool contains(double px, double py) const {
        return px >= x && py >= y && px < x + width && py < y + height;
    }
    Rect intersect(const Rect& o) const;
    bool is_empty() const { return width <= 0.0 || height <= 0.0; }
};

struct EdgeSizes {
    double top = 0.0, right = 0.0, bottom = 0.0, left = 0.0;
    double horizontal() const { return left + right; }
    double vertical() const { return top + bottom; }
};

enum class BoxType : uint8_t {
    kBlock,           // block-level box (display: block | list-item)
    kAnonymousBlock,  // CSS 2.2 §9.2.1.1 wrapper around mixed inline runs
    kLineBox,         // CSS 2.2 §9.4.2 line box inside an IFC
    kInline,          // per-line fragment of an inline-level non-replaced element
    kInlineBlock,     // atomic inline-level box (display: inline-block, button, img)
    kText,            // laid-out text run inside an inline box / line box
    kLineBreak,       // forced break (<br> or preserved '\n')
    kListMarker,      // ::marker for display: list-item (§12.5)
};

struct LayoutBox {
    LayoutBoxId id = kNullBox;
    LayoutBoxId parent = kNullBox;
    std::vector<LayoutBoxId> children;
    BoxType type = BoxType::kBlock;

    style::StyleNodeId style_node = style::kNullStyleNode;  // null for anonymous/line boxes
    dom::NodeId dom_node = dom::kNullNode;
    // Interned in LayoutTree::tag_pool_ (stable heap strings; empty for anonymous/text boxes).
    std::string_view tag{};

    // Border-box rectangle in absolute page (viewport) CSS px.
    Rect border_box;
    EdgeSizes margin;
    EdgeSizes border;
    EdgeSizes padding;

    // Inline fragment text data.
    std::string text;         // rendered UTF-8 slice for kText / kLineBreak / kListMarker
    size_t source_offset = 0;
    double baseline = 0.0;    // distance from border_box.y to baseline (text/inline-block/line)
    bool is_bfc_root = false; // inline-block (and root) establish independent BFCs
    bool top_margin_absorbed = false;  // top margin already committed by ancestor chain
    bool has_inline_children = false;  // any direct child is_inline_level() at box-tree build

    Rect padding_box() const {
        return Rect{border_box.x + border.left, border_box.y + border.top,
                    border_box.width - border.horizontal(), border_box.height - border.vertical()};
    }
    Rect content_box() const {
        return Rect{border_box.x + border.left + padding.left,
                    border_box.y + border.top + padding.top,
                    border_box.width - border.horizontal() - padding.horizontal(),
                    border_box.height - border.vertical() - padding.vertical()};
    }
    Rect margin_box() const {
        return Rect{border_box.x - margin.left, border_box.y - margin.top,
                    border_box.width + margin.horizontal(), border_box.height + margin.vertical()};
    }
    double content_width() const { return border_box.width - border.horizontal() - padding.horizontal(); }
    double content_height() const { return border_box.height - border.vertical() - padding.vertical(); }

    bool is_inline_level() const {
        return type == BoxType::kInline || type == BoxType::kInlineBlock ||
               type == BoxType::kText || type == BoxType::kLineBreak;
    }
};

struct LayoutOptions {
    double viewport_width = 800.0;
    double viewport_height = 600.0;
    size_t max_boxes = 500'000;
};

class LayoutTree {
public:
    explicit LayoutTree(const style::StyleTree& styles) : styles_(&styles) {
        boxes_.push_back(LayoutBox{});
    }

    // Reuse outer boxes_ capacity across full relayouts (~27 MB on 100k boxes: avoids
    // mmap/munmap + kernel zero-page faults on every relayout). Inner box buffers are
    // destroyed with their boxes; tag intern pool is rebuilt for the new pass.
    void reset(const style::StyleTree& styles) {
        styles_ = &styles;
        boxes_.clear();
        boxes_.emplace_back();
        tag_intern_.clear();
        root_ = kNullBox;
        doc_width_ = 0.0;
        doc_height_ = 0.0;
    }

    void reserve(size_t n) {
        if (n + 1 > boxes_.capacity()) boxes_.reserve(n + 1);
    }
    // Default-construct a box directly in boxes_ (single in-place zero-init; caller fills
    // fields via operator[](id) without holding references across further box insertions).
    LayoutBoxId new_box() {
        const auto id = static_cast<LayoutBoxId>(boxes_.size());
        boxes_.emplace_back();
        boxes_.back().id = id;
        return id;
    }
    LayoutBoxId add_box(LayoutBox box) {
        const auto id = static_cast<LayoutBoxId>(boxes_.size());
        box.id = id;
        boxes_.push_back(std::move(box));
        return id;
    }
    const LayoutBox& operator[](LayoutBoxId id) const { return boxes_[id]; }
    LayoutBox& operator[](LayoutBoxId id) { return boxes_[id]; }
    const std::vector<LayoutBox>& boxes() const { return boxes_; }
    LayoutBoxId root() const { return root_; }
    void set_root(LayoutBoxId id) { root_ = id; }
    const style::StyleTree& styles() const { return *styles_; }
    const style::ComputedStyle& style_of(LayoutBoxId id) const {
        if (boxes_[id].style_node != style::kNullStyleNode) {
            return (*styles_)[boxes_[id].style_node].style;
        }
        return style_of_slow(id);
    }
    std::string_view intern_tag(std::string_view tag) {
        if (tag.empty()) return {};
        auto it = tag_intern_.find(tag);
        if (it != tag_intern_.end()) return *it->second;
        auto owned = std::make_unique<std::string>(tag);
        std::string_view sv = *owned;
        tag_intern_.emplace(sv, std::move(owned));
        return sv;
    }

    // Deepest box whose border box (or padding box for text/inline) contains (x, y).
    LayoutBoxId hit_test(double x, double y) const;

    double document_height() const { return doc_height_; }
    double document_width() const { return doc_width_; }
    void set_document_extent(double w, double h) { doc_width_ = w; doc_height_ = h; }

    std::string to_debug_tree() const;

private:
    const style::ComputedStyle& style_of_slow(LayoutBoxId id) const;
    const style::StyleTree* styles_;
    std::vector<LayoutBox> boxes_;
    std::unordered_map<std::string_view, std::unique_ptr<std::string>> tag_intern_;
    LayoutBoxId root_ = kNullBox;
    double doc_width_ = 0.0;
    double doc_height_ = 0.0;
};

// CSS 2.2 §9.2: StyleTree -> formatting box tree (anonymous blocks around inline
// runs in mixed containers; display:none subtrees omitted; collapsible whitespace
// between blocks omitted).
LayoutBoxId build_box_tree(const style::StyleTree& styles, LayoutTree& out);

// Runs block & inline layout over `tree` using `measurer`.
void layout_tree(LayoutTree& tree, const TextMeasurer& measurer, const LayoutOptions& opts = {});

// Convenience: StyleTree -> LayoutTree (built + laid out).
LayoutTree build_and_layout(const style::StyleTree& styles, const TextMeasurer& measurer,
                            const LayoutOptions& opts = {});
// Capacity-reusing variant: clears `out` in place and rebuilds box tree + layout.
void build_and_layout_into(const style::StyleTree& styles, const TextMeasurer& measurer,
                           LayoutTree& out, const LayoutOptions& opts = {});

// Used line-height in px (§10.8.1).
double used_line_height(const style::ComputedStyle& style, const FontMetrics& fm);

// Phase 5 wireframe artifact (SVG, viewable directly before PNG rasterizer exists).
std::string layout_tree_to_wireframe_svg(const LayoutTree& tree);

}  // namespace toy::layout

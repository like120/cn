#include "toy/layout/layout_tree.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>

#include "toy/util/string.hpp"

namespace toy::layout {

namespace {

bool collapses_ws(style::WhiteSpace ws) {
    return ws == style::WhiteSpace::kNormal || ws == style::WhiteSpace::kNowrap ||
           ws == style::WhiteSpace::kPreLine;
}

bool contains_block_descendant(const style::StyleTree& st, style::StyleNodeId sid) {
    std::vector<style::StyleNodeId> stack(st[sid].children.rbegin(), st[sid].children.rend());
    while (!stack.empty()) {
        const auto id = stack.back();
        stack.pop_back();
        const auto& n = st[id];
        if (n.subtree_display_none || n.is_text) continue;
        // Atomic inline-level boxes (inline-block) establish their own BFC and are
        // NEVER split around block children (CSS 2.2 §9.2.1.1 applies to inline boxes).
        if (n.style.display == style::Display::kInlineBlock) continue;
        if (n.style.is_block_level()) return true;
        for (auto it = n.children.rbegin(); it != n.children.rend(); ++it) stack.push_back(*it);
    }
    return false;
}

LayoutBox make_box_for(const style::StyleTree& st, style::StyleNodeId sid) {
    const auto& sn = st[sid];
    LayoutBox box;
    box.style_node = sid;
    box.dom_node = sn.dom_node;
    if (sn.is_text) {
        box.type = BoxType::kText;
        box.text = sn.text;
        return box;
    }
    box.tag = std::string(st.document().tag_name(sn.dom_node));
    if (box.tag == "br") {
        box.type = BoxType::kLineBreak;
    } else if (sn.style.display == style::Display::kInlineBlock || box.tag == "img" ||
               box.tag == "input" || box.tag == "select" || box.tag == "textarea") {
        box.type = BoxType::kInlineBlock;
        box.is_bfc_root = true;  // CSS 2.2 §9.4.1: inline-blocks establish new BFCs
    } else if (sn.style.is_block_level()) {
        box.type = BoxType::kBlock;
    } else {
        box.type = BoxType::kInline;
    }
    return box;
}

void append_inline_children(const style::StyleTree& st, LayoutTree& tree, LayoutBoxId parent_box,
                            style::StyleNodeId style_parent);
void append_block_children(const style::StyleTree& st, LayoutTree& tree, LayoutBoxId block_box,
                           style::StyleNodeId style_parent);

LayoutBoxId materialize(const style::StyleTree& st, LayoutTree& tree, style::StyleNodeId sid) {
    LayoutBox b = make_box_for(st, sid);
    const LayoutBoxId bid = tree.add_box(b);
    if (!st[sid].is_text) {
        if (tree[bid].is_inline_level() && tree[bid].type != BoxType::kInlineBlock) {
            append_inline_children(st, tree, bid, sid);
        } else {
            append_block_children(st, tree, bid, sid);
        }
    }
    return bid;
}

// Splits inline subtrees containing blocks around block boundaries (§9.2.1.1).
void expand_for_block(const style::StyleTree& st, LayoutTree& tree, style::StyleNodeId sid,
                      std::vector<LayoutBoxId>& out) {
    if (st[sid].is_text || st[sid].style.is_block_level() ||
        st[sid].style.display == style::Display::kInlineBlock ||
        !contains_block_descendant(st, sid)) {
        out.push_back(materialize(st, tree, sid));
        return;
    }
    std::vector<LayoutBoxId> segment;
    auto flush_segment = [&] {
        if (segment.empty()) return;
        LayoutBox frag = make_box_for(st, sid);
        frag.type = BoxType::kInline;
        frag.children = std::move(segment);
        const LayoutBoxId fid = tree.add_box(frag);
        for (LayoutBoxId c : tree[fid].children) tree[c].parent = fid;
        out.push_back(fid);
        segment.clear();
    };
    for (style::StyleNodeId cid : st[sid].children) {
        if (st[cid].subtree_display_none) continue;
        if (!st[cid].is_text &&
            (st[cid].style.is_block_level() || contains_block_descendant(st, cid))) {
            flush_segment();
            expand_for_block(st, tree, cid, out);
        } else {
            segment.push_back(materialize(st, tree, cid));
        }
    }
    flush_segment();
}

void append_inline_children(const style::StyleTree& st, LayoutTree& tree, LayoutBoxId parent_box,
                            style::StyleNodeId style_parent) {
    for (style::StyleNodeId cid : st[style_parent].children) {
        if (st[cid].subtree_display_none) continue;
        const LayoutBoxId bid = materialize(st, tree, cid);
        tree[bid].parent = parent_box;
        tree[parent_box].children.push_back(bid);
    }
}

void append_block_children(const style::StyleTree& st, LayoutTree& tree, LayoutBoxId block_box,
                           style::StyleNodeId style_parent) {
    std::vector<LayoutBoxId> items;
    for (style::StyleNodeId cid : st[style_parent].children) {
        if (st[cid].subtree_display_none) continue;
        expand_for_block(st, tree, cid, items);
    }

    bool has_block = false;
    for (LayoutBoxId bid : items) {
        if (!tree[bid].is_inline_level()) has_block = true;
    }

    if (!has_block) {
        // Block container with only inline-level children establishes an IFC directly
        // (CSS 2.2 §9.2.1.1 — no anonymous block wrapper needed).
        for (LayoutBoxId bid : items) {
            tree[bid].parent = block_box;
            tree[block_box].children.push_back(bid);
        }
        return;
    }

    // Mixed block + inline: wrap each consecutive inline run in an anonymous block
    // unless the run is solely collapsible whitespace (§9.2.1.1 / §16.6.1).
    std::vector<LayoutBoxId> inline_run;
    auto flush = [&] {
        if (inline_run.empty()) return;
        bool meaningful = false;
        for (LayoutBoxId bid : inline_run) {
            const auto& b = tree[bid];
            if (b.type != BoxType::kText) {
                meaningful = true;
            } else {
                const auto& sn = st[b.style_node];
                if (!collapses_ws(sn.style.white_space) ||
                    !std::all_of(b.text.begin(), b.text.end(), util::is_ascii_whitespace)) {
                    meaningful = true;
                }
            }
        }
        if (meaningful) {
            LayoutBox anon;
            anon.type = BoxType::kAnonymousBlock;
            anon.parent = block_box;
            anon.children = std::move(inline_run);
            const auto aid = tree.add_box(std::move(anon));
            tree[block_box].children.push_back(aid);
            for (LayoutBoxId cid : tree[aid].children) tree[cid].parent = aid;
        }
        inline_run.clear();
    };

    for (LayoutBoxId bid : items) {
        if (tree[bid].is_inline_level()) {
            inline_run.push_back(bid);
        } else {
            flush();
            tree[bid].parent = block_box;
            tree[block_box].children.push_back(bid);
        }
    }
    flush();
}

std::string escape_xml(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else if (static_cast<unsigned char>(c) >= 0x20) out += c;
    }
    return out;
}

}  // namespace

Rect Rect::intersect(const Rect& o) const {
    const double nx = std::max(x, o.x);
    const double ny = std::max(y, o.y);
    const double nr = std::min(right(), o.right());
    const double nb = std::min(bottom(), o.bottom());
    return Rect{nx, ny, std::max(0.0, nr - nx), std::max(0.0, nb - ny)};
}

const style::ComputedStyle& LayoutTree::style_of(LayoutBoxId id) const {
    for (LayoutBoxId cur = id; cur != kNullBox; cur = boxes_[cur].parent) {
        if (boxes_[cur].style_node != style::kNullStyleNode) {
            return (*styles_)[boxes_[cur].style_node].style;
        }
    }
    return (*styles_)[styles_->root()].style;
}

LayoutBoxId LayoutTree::hit_test(double x, double y) const {
    if (!root_) return kNullBox;
    // Forward pre-order matching paint order: later (deeper / later-sibling) boxes
    // paint on top, so keep the LAST hit rather than returning the root immediately.
    LayoutBoxId best = kNullBox;
    std::vector<LayoutBoxId> stack{root_};
    while (!stack.empty()) {
        const LayoutBoxId id = stack.back();
        stack.pop_back();
        const auto& b = boxes_[id];
        if (style_of(id).visibility == style::Visibility::kHidden) continue;
        const Rect probe = (b.type == BoxType::kText || b.type == BoxType::kListMarker)
                               ? b.border_box
                               : b.padding_box();
        if (b.type != BoxType::kLineBox && b.type != BoxType::kAnonymousBlock &&
            probe.contains(x, y)) {
            best = id;
        }
        for (auto it = b.children.rbegin(); it != b.children.rend(); ++it) stack.push_back(*it);
    }
    return best ? best : root_;
}

double used_line_height(const style::ComputedStyle& style, const FontMetrics& fm) {
    switch (style.line_height.kind) {
        case style::LineHeight::Kind::kNormal: return fm.normal_line_height();
        case style::LineHeight::Kind::kMultiplier: return style.line_height.value * style.font_size;
        case style::LineHeight::Kind::kPx: return style.line_height.value;
    }
    return fm.normal_line_height();
}

LayoutBoxId build_box_tree(const style::StyleTree& styles, LayoutTree& out) {
    if (!styles.root() || styles[styles.root()].subtree_display_none) return kNullBox;
    out.reserve(styles.nodes().size() * 2);
    LayoutBox root = make_box_for(styles, styles.root());
    root.type = BoxType::kBlock;
    root.is_bfc_root = true;  // root element establishes the root BFC (§9.4.1)
    const LayoutBoxId rid = out.add_box(root);
    out.set_root(rid);
    append_block_children(styles, out, rid, styles.root());
    return rid;
}

std::string LayoutTree::to_debug_tree() const {
    std::ostringstream os;
    std::vector<std::pair<LayoutBoxId, size_t>> stack;
    if (root_) stack.emplace_back(root_, 0);
    while (!stack.empty()) {
        const auto [id, d] = stack.back();
        stack.pop_back();
        const auto& b = boxes_[id];
        os << std::string(d * 2, ' ');
        const auto& st = style_of(id);
        const std::string_view tag = b.dom_node ? styles_->document().tag_name(b.dom_node) : "";
        switch (b.type) {
            case BoxType::kBlock: os << "Block <" << tag << ">"; break;
            case BoxType::kAnonymousBlock: os << "AnonymousBlock"; break;
            case BoxType::kLineBox: os << "LineBox"; break;
            case BoxType::kInline: os << "Inline <" << tag << ">"; break;
            case BoxType::kInlineBlock: os << "InlineBlock <" << tag << ">"; break;
            case BoxType::kLineBreak: os << "LineBreak"; break;
            case BoxType::kListMarker: os << "ListMarker"; break;
            case BoxType::kText: {
                os << "Text \"";
                std::string preview = b.text;
                if (preview.size() > 40) preview = preview.substr(0, 37) + "...";
                for (char c : preview) {
                    if (c == '\n') os << "\\n";
                    else if (c == '\t') os << "\\t";
                    else if (c == '"') os << "\\\"";
                    else os << c;
                }
                os << "\"";
                break;
            }
        }
        if (b.style_node && !styles_->document().element_id(b.dom_node).empty()) {
            os << " #" << styles_->document().element_id(b.dom_node);
        }
        char buf[192];
        std::snprintf(buf, sizeof(buf), " border=[%.2f,%.2f %.2fx%.2f] content=[%.2f,%.2f %.2fx%.2f]",
                      b.border_box.x, b.border_box.y, b.border_box.width, b.border_box.height,
                      b.content_box().x, b.content_box().y, b.content_width(), b.content_height());
        os << buf;
        if (b.margin.top || b.margin.right || b.margin.bottom || b.margin.left) {
            std::snprintf(buf, sizeof(buf), " m=(%g %g %g %g)", b.margin.top, b.margin.right,
                          b.margin.bottom, b.margin.left);
            os << buf;
        }
        if (st.display == style::Display::kListItem) os << " [list-item]";
        os << "\n";
        for (auto it = b.children.rbegin(); it != b.children.rend(); ++it) {
            stack.emplace_back(*it, d + 1);
        }
    }
    return os.str();
}

std::string layout_tree_to_wireframe_svg(const LayoutTree& tree) {
    const int w = static_cast<int>(std::ceil(std::max(320.0, tree.document_width())));
    const int h = static_cast<int>(std::ceil(std::max(240.0, tree.document_height())));
    std::ostringstream os;
    os << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << w << "\" height=\"" << h
       << "\" viewBox=\"0 0 " << w << " " << h << "\" font-family=\"monospace\" font-size=\"10\">\n"
       << "<rect width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>\n";
    for (const auto& b : tree.boxes()) {
        if (b.id == kNullBox) continue;
        const char* stroke = "#3b82f6";
        const char* fill = "rgba(59,130,246,0.05)";
        switch (b.type) {
            case BoxType::kBlock: stroke = "#2563eb"; break;
            case BoxType::kAnonymousBlock: stroke = "#a855f7"; fill = "none"; break;
            case BoxType::kLineBox: stroke = "#cbd5e1"; fill = "none"; break;
            case BoxType::kInline: stroke = "#10b981"; fill = "rgba(16,185,129,0.06)"; break;
            case BoxType::kInlineBlock: stroke = "#f59e0b"; fill = "rgba(245,158,11,0.10)"; break;
            case BoxType::kText: stroke = "#ef4444"; fill = "rgba(239,68,68,0.08)"; break;
            case BoxType::kLineBreak:
            case BoxType::kListMarker: stroke = "#ec4899"; fill = "none"; break;
        }
        if (b.type == BoxType::kLineBox) continue;
        const auto r = b.border_box;
        os << "<rect x=\"" << r.x << "\" y=\"" << r.y << "\" width=\"" << std::max(0.0, r.width)
           << "\" height=\"" << std::max(0.0, r.height) << "\" fill=\"" << fill
           << "\" stroke=\"" << stroke << "\" stroke-width=\"0.75\" stroke-dasharray=\""
           << (b.type == BoxType::kAnonymousBlock ? "3,2" : "none") << "\"/>";
        if (b.type == BoxType::kText && !b.text.empty() && r.height > 8) {
            os << "<text x=\"" << r.x << "\" y=\"" << r.y + std::min(r.height - 1.0, b.baseline)
               << "\" fill=\"#b91c1c\">" << escape_xml(b.text) << "</text>";
        }
        os << "\n";
    }
    os << "</svg>\n";
    return os.str();
}

}  // namespace toy::layout

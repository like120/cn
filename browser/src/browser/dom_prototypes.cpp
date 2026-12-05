#include <algorithm>
#include <cmath>
#include <sstream>
#include <unordered_set>

#include "dom_internal.hpp"
#include "toy/html/parser.hpp"

namespace toy::browser::dom_detail {

namespace {

Value wrap_or_null(DomBindings& b, dom::NodeId id) {
    if (!id || !b.document().is_valid(id)) return Value(nullptr);
    Value v = b.wrap_node(id);
    return v.is_object() ? v : Value(nullptr);
}

std::vector<std::string> class_tokens(const dom::Document& doc, dom::NodeId el) {
    std::vector<std::string> out;
    auto attr = doc.get_attribute(el, "class");
    if (!attr) return out;
    for (std::string_view sv : util::split_ascii_whitespace(*attr)) {
        std::string s(sv);
        if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(std::move(s));
    }
    return out;
}

void write_class_tokens(DomBindings& b, dom::NodeId el, const std::vector<std::string>& tokens) {
    std::string joined;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i) joined.push_back(' ');
        joined += tokens[i];
    }
    if (auto old = b.document().get_attribute(el, "class"); old && *old == joined) return;
    b.document().set_attribute(el, "class", joined);
    b.notify_mutated();
}

void notify_attribute_change(DomBindings& b, dom::NodeId el, std::string_view lowered_name) {
    if (lowered_name == "style") {
        b.notify_inline_style_mutated(el);
        return;
    }
    const std::string_view tag = b.document().tag_name(el);
    if (tag == "style" || tag == "link") {
        // Stylesheet enablement / media / rel changed: drop cached RuleSet too.
        b.notify_mutated(DirtyHint::kLayout);
        return;
    }
    b.notify_mutated();
}

bool valid_token(DomBindings& b, std::string_view t) {
    if (t.empty()) {
        b.vm().raise("SyntaxError", "DOMTokenList token must not be empty");
        return false;
    }
    for (char c : t) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
            b.vm().raise("InvalidCharacterError", "DOMTokenList token contains ASCII whitespace");
            return false;
        }
    }
    return true;
}

// Recursively clones a subtree between two Document arenas (depth-bounded).
dom::NodeId clone_subtree_into(dom::Document& dst, const dom::Document& src, dom::NodeId src_id,
                               bool deep, uint32_t depth = 0) {
    if (!src_id || depth > 512) return dom::kNullNode;
    const dom::Node& sn = src.node(src_id);
    dom::NodeId out = dom::kNullNode;
    if (sn.is_element()) {
        const auto* se = src.as_element(src_id);
        out = dst.create_element(se->tag_name);
        for (const auto& a : se->attributes) dst.set_attribute(out, a.name, a.value);
    } else if (sn.is_text()) {
        out = dst.create_text(src.as_text(src_id)->data);
    } else if (sn.is_comment()) {
        out = dst.create_comment(std::get<dom::CommentData>(sn.data).data);
    } else {
        return dom::kNullNode;
    }
    if (deep) {
        for (dom::NodeId c : src.children(src_id)) {
            dom::NodeId cc = clone_subtree_into(dst, src, c, true, depth + 1);
            if (cc) dst.append_child(out, cc);
        }
    }
    return out;
}

// CSSOM value serialization: colors -> rgb()/rgba(), lengths via JS number formatting.
std::string cssom_value_string(const css::CssValue& v) {
    if (const auto* col = css::get_if<css::Color>(&v)) {
        char buf[64];
        if (col->a == 255) {
            std::snprintf(buf, sizeof(buf), "rgb(%u, %u, %u)", col->r, col->g, col->b);
        } else {
            std::string a = js::number_to_string(static_cast<double>(col->a) / 255.0);
            std::snprintf(buf, sizeof(buf), "rgba(%u, %u, %u, ", col->r, col->g, col->b);
            return std::string(buf) + a + ")";
        }
        return buf;
    }
    if (const auto* len = css::get_if<css::Length>(&v)) {
        static constexpr std::string_view kUnits[] = {
            "px", "em", "rem", "vw", "vh", "vmin", "vmax", "pt", "pc", "cm", "mm", "in"};
        return js::number_to_string(len->value) +
               std::string(kUnits[static_cast<int>(len->unit)]);
    }
    if (const auto* pct = css::get_if<css::Percentage>(&v)) {
        return js::number_to_string(pct->value) + "%";
    }
    if (const auto* num = css::get_if<css::Number>(&v)) {
        return js::number_to_string(num->value);
    }
    if (const auto* list = css::get_if<css::ListValue>(&v)) {
        std::string out;
        for (size_t i = 0; i < list->items.size(); ++i) {
            if (i) out += list->comma_separated ? ", " : " ";
            out += cssom_value_string(list->items[i]);
        }
        return out;
    }
    return css::value_to_string(v);
}

std::vector<css::Declaration> expand_property_names(std::string_view kebab_name) {
    std::string src = std::string(kebab_name) + ": inherit";
    return css::parse_inline_style(src);
}

// Finds winning declaration for exact longhand `name` (!important beats normal; later beats earlier).
const css::Declaration* find_winning(const std::vector<css::Declaration>& decls,
                                     std::string_view name, size_t* index_out = nullptr) {
    const css::Declaration* best = nullptr;
    size_t best_idx = 0;
    for (size_t i = 0; i < decls.size(); ++i) {
        if (!same_decl_prop(decls[i], name)) continue;
        if (!best || decls[i].important || !best->important) {
            best = &decls[i];
            best_idx = i;
        }
    }
    if (best && index_out) *index_out = best_idx;
    return best;
}

std::string collapse_4sides(const std::string& t, const std::string& r,
                            const std::string& b, const std::string& l) {
    if (l != r) return t + " " + r + " " + b + " " + l;
    if (b != t) return t + " " + r + " " + b;
    if (r != t) return t + " " + r;
    return t;
}

std::string size_css(const style::Size& s) {
    using K = style::Size::Kind;
    switch (s.kind) {
        case K::kAuto: return "auto";
        case K::kNone: return "none";
        case K::kPx: return js::number_to_string(s.value) + "px";
        case K::kPercent: return js::number_to_string(s.value) + "%";
        case K::kCalc: return "calc(" + s.calc_expr + ")";
    }
    return "auto";
}

std::string px_css(double v) { return js::number_to_string(v) + "px"; }

// ---- EventTarget ----

struct ListenerFlags {
    bool capture = false;
    bool once = false;
    bool passive = false;
};

ListenerFlags parse_listener_options(CallContext& ctx, Value opt, Completion& c) {
    ListenerFlags f;
    if (opt.is_bool()) {
        f.capture = opt.u.boolean;
    } else if (opt.is_object()) {
        f.capture = ctx.vm.to_boolean(ctx.vm.get_prop(opt, "capture", c));
        f.once = ctx.vm.to_boolean(ctx.vm.get_prop(opt, "once", c));
        f.passive = ctx.vm.to_boolean(ctx.vm.get_prop(opt, "passive", c));
    }
    return f;
}

Object* require_event_target(CallContext& ctx, DomBindings& b) {
    if (!ctx.this_val.is_object()) {
        ctx.vm.raise("TypeError", "Illegal invocation on EventTarget");
        return nullptr;
    }
    Object* o = ctx.this_val.as_object();
    if (o == b.window_object() || b.unwrap_node(ctx.this_val)) return o;
    // Allow plain objects created as EventTargets too.
    if (o->host_kind == kHostNone) return o;
    ctx.vm.raise("TypeError", "Illegal invocation on EventTarget");
    return nullptr;
}

Value native_addEventListener(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    Object* target = require_event_target(ctx, *b);
    if (!target) return {};
    Completion c;
    std::string type = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    Value cb = ctx.arg(1);
    if (cb.is_nullish()) return {};
    if (!cb.is_object()) return {};  // non-callable non-object ignored per Web IDL callback
    ListenerFlags flags = parse_listener_options(ctx, ctx.arg(2), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);

    Value list_v = get_hid(target, "listeners");
    Object* list = nullptr;
    if (list_v.is_object() && list_v.as_object()->as_array()) {
        list = list_v.as_object();
    } else {
        list = ctx.vm.new_array();
        set_hid(target, "listeners", Value(list));
    }
    auto* ad = list->as_array();
    for (const Value& item : ad->elems) {
        if (!item.is_object()) continue;
        Object* rec = item.as_object();
        if (hid_bool(rec, "removed")) continue;
        Value rt = get_hid(rec, "type");
        if (rt.is_string() && rt.u.string->utf8 == type &&
            hid_bool(rec, "capture") == flags.capture &&
            get_hid(rec, "callback").strict_equals(cb)) {
            return {};  // duplicate (type, callback, capture) ignored per DOM Standard
        }
    }
    Object* rec = ctx.vm.new_object(nullptr);
    set_hid(rec, "type", ctx.vm.str(type));
    set_hid(rec, "callback", cb);
    set_hid(rec, "capture", Value(flags.capture));
    set_hid(rec, "once", Value(flags.once));
    set_hid(rec, "passive", Value(flags.passive));
    set_hid(rec, "removed", Value(false));
    ad->elems.push_back(Value(rec));
    ad->present.push_back(true);
    return {};
}

Value native_removeEventListener(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    Object* target = require_event_target(ctx, *b);
    if (!target) return {};
    Completion c;
    std::string type = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    Value cb = ctx.arg(1);
    ListenerFlags flags = parse_listener_options(ctx, ctx.arg(2), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    Value list_v = get_hid(target, "listeners");
    if (auto* ad = list_v.is_object() ? list_v.as_object()->as_array() : nullptr) {
        for (const Value& item : ad->elems) {
            if (!item.is_object()) continue;
            Object* rec = item.as_object();
            if (hid_bool(rec, "removed")) continue;
            Value rt = get_hid(rec, "type");
            if (rt.is_string() && rt.u.string->utf8 == type &&
                hid_bool(rec, "capture") == flags.capture &&
                get_hid(rec, "callback").strict_equals(cb)) {
                set_hid(rec, "removed", Value(true));
            }
        }
    }
    return {};
}

Value native_dispatchEvent(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    if (!ctx.this_val.is_object()) return ctx.vm.raise("TypeError", "Illegal invocation");
    if (!ctx.arg(0).is_object())
        return ctx.vm.raise("TypeError", "dispatchEvent argument must be an Event");
    Object* ev = ctx.arg(0).as_object();
    if (!get_hid(ev, "type").is_string())
        return ctx.vm.raise("TypeError", "dispatchEvent argument must be an Event");
    if (ctx.this_val.as_object() == b->window_object()) {
        // Dispatch directly at window (no DOM target).
        if (hid_bool(ev, "dispatching"))
            return ctx.vm.raise("InvalidStateError", "Event is already being dispatched");
        set_hid(ev, "target", Value(b->window_object()));
        set_hid(ev, "currentTarget", Value(b->window_object()));
        set_hid(ev, "eventPhase", Value(2.0));
        set_hid(ev, "dispatching", Value(true));
        set_hid(ev, "stop", Value(false));
        set_hid(ev, "stopNow", Value(false));
        set_hid(ev, "path", Value(ctx.vm.new_array({Value(b->window_object())})));
        b->dispatch_on_window_only(ev);
        return Value(!hid_bool(ev, "defaultPrevented"));
    }
    dom::NodeId target = b->unwrap_node(ctx.this_val);
    if (!target) return ctx.vm.raise("TypeError", "Illegal invocation on EventTarget");
    bool ok = b->dispatch_event_object(target, ev);
    return Value(ok);
}

// ---- on* IDL event handler accessors ----

Value native_on_get(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return Value(nullptr);
    std::string key = "idl:" + ctx.callee->props.find("\x01ev")->value.u.string->utf8;
    Value v = get_hid(ctx.this_val.as_object(), key);
    return v.is_undefined() ? Value(nullptr) : v;
}

Value native_on_set(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return {};
    std::string key = "idl:" + ctx.callee->props.find("\x01ev")->value.u.string->utf8;
    Value v = ctx.arg(0);
    if (!v.is_object() || !v.as_object()->callable()) v = Value(nullptr);
    set_hid(ctx.this_val.as_object(), key, v);
    return {};
}

void def_on_handler(DomBindings& b, Object* proto, std::string_view name) {
    Object* g = b.vm().new_native("get " + std::string(name), native_on_get, 0, b.binding_handle());
    Object* s = b.vm().new_native("set " + std::string(name), native_on_set, 1, b.binding_handle());
    g->props.set("\x01ev", Property{b.vm().str(name)});
    s->props.set("\x01ev", Property{b.vm().str(name)});
    proto->props.set(std::string(name),
                     Property{{}, g, s, static_cast<uint8_t>(js::kConfigurable | js::kEnumerable), true});
}

// ---- Node ----

Value native_nodeType(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    const dom::Node& n = b->document().node(id);
    return Value(n.is_element() ? 1.0 : n.is_text() ? 3.0 : n.is_comment() ? 8.0 : 9.0);
}

Value native_nodeName(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    const auto& doc = b->document();
    const dom::Node& n = doc.node(id);
    if (n.is_element()) return ctx.vm.str_owned(upper_ascii(doc.tag_name(id)));
    if (n.is_text()) return ctx.vm.str("#text");
    if (n.is_comment()) return ctx.vm.str("#comment");
    return ctx.vm.str("#document");
}

Value native_nodeValue_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    const dom::Node& n = b->document().node(id);
    if (n.is_text()) return ctx.vm.str(b->document().as_text(id)->data);
    if (n.is_comment()) return ctx.vm.str(std::get<dom::CommentData>(n.data).data);
    return Value(nullptr);
}

Value native_nodeValue_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    const dom::Node& n = b->document().node(id);
    if (!n.is_text() && !n.is_comment()) return {};
    Completion c;
    std::string s = ctx.arg(0).is_nullish() ? "" : ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (n.is_text()) b->document().set_text_content(id, s);
    else {
        std::get<dom::CommentData>(b->document().node(id).data).data = s;
        b->document().mark_dirty(id, dom::DirtyFlags::kAll);
    }
    b->notify_mutated(DirtyHint::kLayout);
    return {};
}

Value native_textContent_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    if (b->document().node(id).is_document()) return Value(nullptr);
    return ctx.vm.str_owned(b->document().text_content(id));
}

Value native_textContent_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    if (b->document().node(id).is_document()) return {};
    Completion c;
    std::string s = ctx.arg(0).is_nullish() ? "" : ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    b->document().set_text_content(id, s);
    b->notify_mutated(DirtyHint::kLayout);
    return {};
}

enum class NavRel { kParentNode, kParentElement, kFirstChild, kLastChild, kNextSibling, kPrevSibling,
                    kFirstElementChild, kLastElementChild, kOwnerDocument };

template <NavRel R>
Value native_nav(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    const auto& doc = b->document();
    if constexpr (R == NavRel::kOwnerDocument) {
        if (doc.node(id).is_document()) return Value(nullptr);
        return Value(b->document_object());
    } else if constexpr (R == NavRel::kParentNode) {
        return wrap_or_null(*b, doc.parent(id));
    } else if constexpr (R == NavRel::kParentElement) {
        dom::NodeId p = doc.parent(id);
        return (p && doc.node(p).is_element()) ? wrap_or_null(*b, p) : Value(nullptr);
    } else if constexpr (R == NavRel::kFirstChild) {
        return wrap_or_null(*b, doc.first_child(id));
    } else if constexpr (R == NavRel::kLastChild) {
        return wrap_or_null(*b, doc.last_child(id));
    } else if constexpr (R == NavRel::kNextSibling) {
        return wrap_or_null(*b, doc.next_sibling(id));
    } else if constexpr (R == NavRel::kPrevSibling) {
        return wrap_or_null(*b, doc.prev_sibling(id));
    } else if constexpr (R == NavRel::kFirstElementChild) {
        for (dom::NodeId c : doc.children(id))
            if (doc.node(c).is_element()) return wrap_or_null(*b, c);
        return Value(nullptr);
    } else if constexpr (R == NavRel::kLastElementChild) {
        for (dom::NodeId c = doc.last_child(id); c; c = doc.prev_sibling(c))
            if (doc.node(c).is_element()) return wrap_or_null(*b, c);
        return Value(nullptr);
    }
}

template <bool kElementsOnly>
Value native_child_list(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    const auto& doc = b->document();
    std::vector<Value> items;
    for (dom::NodeId c : doc.children(id)) {
        if constexpr (kElementsOnly) {
            if (!doc.node(c).is_element()) continue;
        }
        items.push_back(b->wrap_node(c));
    }
    return Value(ctx.vm.new_array(std::move(items)));
}

Value native_childElementCount(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    const auto& doc = b->document();
    size_t n = 0;
    for (dom::NodeId c : doc.children(id))
        if (doc.node(c).is_element()) ++n;
    return Value(static_cast<double>(n));
}

Value native_isConnected(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    return Value(b->document().is_ancestor(b->document().root(), id));
}

Value native_contains(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    dom::NodeId other = b->unwrap_node(ctx.arg(0));
    if (!other) return Value(false);
    return Value(b->document().is_ancestor(id, other));
}

Value native_appendChild(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId parent = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!parent) return {};
    dom::NodeId child = b->unwrap_node(ctx.arg(0));
    if (!child) return ctx.vm.raise("TypeError", "appendChild argument must be a Node");
    try {
        b->document().append_child(parent, child);
    } catch (const std::invalid_argument& e) {
        return ctx.vm.raise("HierarchyRequestError", e.what());
    }
    b->notify_mutated(DirtyHint::kLayout);
    return b->wrap_node(child);
}

Value native_insertBefore(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId parent = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!parent) return {};
    dom::NodeId child = b->unwrap_node(ctx.arg(0));
    if (!child) return ctx.vm.raise("TypeError", "insertBefore first argument must be a Node");
    dom::NodeId ref = ctx.arg(1).is_nullish() ? dom::kNullNode : b->unwrap_node(ctx.arg(1));
    if (!ctx.arg(1).is_nullish() && !ref)
        return ctx.vm.raise("TypeError", "insertBefore reference must be a Node or null");
    try {
        b->document().insert_before(parent, child, ref);
    } catch (const std::invalid_argument& e) {
        return ctx.vm.raise("NotFoundError", e.what());
    }
    b->notify_mutated(DirtyHint::kLayout);
    return b->wrap_node(child);
}

Value native_removeChild(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId parent = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!parent) return {};
    dom::NodeId child = b->unwrap_node(ctx.arg(0));
    if (!child) return ctx.vm.raise("TypeError", "removeChild argument must be a Node");
    try {
        b->document().remove_child(parent, child);
    } catch (const std::invalid_argument& e) {
        return ctx.vm.raise("NotFoundError", e.what());
    }
    b->notify_mutated(DirtyHint::kLayout);
    return b->wrap_node(child);
}

Value native_replaceChild(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId parent = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!parent) return {};
    dom::NodeId next = b->unwrap_node(ctx.arg(0));
    dom::NodeId old = b->unwrap_node(ctx.arg(1));
    if (!next || !old) return ctx.vm.raise("TypeError", "replaceChild arguments must be Nodes");
    try {
        b->document().insert_before(parent, next, old);
        b->document().remove_child(parent, old);
    } catch (const std::invalid_argument& e) {
        return ctx.vm.raise("HierarchyRequestError", e.what());
    }
    b->notify_mutated(DirtyHint::kLayout);
    return b->wrap_node(old);
}

Value native_node_remove(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    dom::NodeId p = b->document().parent(id);
    if (p) {
        b->document().remove_child(p, id);
        b->notify_mutated(DirtyHint::kLayout);
    }
    return {};
}

Value native_cloneNode(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    if (b->document().node(id).is_document())
        return ctx.vm.raise("NotSupportedError", "Cloning a Document is not supported");
    bool deep = ctx.vm.to_boolean(ctx.arg(0));
    dom::NodeId copy = clone_subtree_into(b->document(), b->document(), id, deep);
    return wrap_or_null(*b, copy);
}

// Variadic ChildNode/ParentNode convenience: append(...nodesOrStrings), prepend(...),
// before(...), after(...), replaceChildren(...), replaceWith(...).
enum class SpliceMode { kAppend, kPrepend, kReplaceChildren, kBefore, kAfter, kReplaceWith };

template <SpliceMode M>
Value native_splice(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    auto& doc = b->document();
    dom::NodeId parent = id;
    dom::NodeId ref = dom::kNullNode;
    if constexpr (M == SpliceMode::kPrepend) ref = doc.first_child(id);
    if constexpr (M == SpliceMode::kBefore || M == SpliceMode::kAfter || M == SpliceMode::kReplaceWith) {
        parent = doc.parent(id);
        if (!parent) return {};
        ref = (M == SpliceMode::kAfter) ? doc.next_sibling(id) : id;
    }
    std::vector<dom::NodeId> incoming;
    Completion c;
    for (size_t i = 0; i < ctx.args.size(); ++i) {
        dom::NodeId n = b->unwrap_node(ctx.args[i]);
        if (n) incoming.push_back(n);
        else {
            std::string s = ctx.vm.to_utf8(ctx.args[i], c);
            if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
            incoming.push_back(doc.create_text(s));
        }
    }
    try {
        if constexpr (M == SpliceMode::kReplaceChildren) {
            while (dom::NodeId c = doc.first_child(id)) doc.remove_child(id, c);
        }
        if constexpr (M == SpliceMode::kAppend || M == SpliceMode::kReplaceChildren) {
            for (dom::NodeId n : incoming) doc.append_child(parent, n);
        } else {
            for (dom::NodeId n : incoming) doc.insert_before(parent, n, ref);
        }
        if constexpr (M == SpliceMode::kReplaceWith) {
            if (doc.parent(id) == parent) doc.remove_child(parent, id);
        }
    } catch (const std::invalid_argument& e) {
        return ctx.vm.raise("HierarchyRequestError", e.what());
    }
    b->notify_mutated(DirtyHint::kLayout);
    return {};
}

// ---- Selectors (shared by Element & Document) ----

Value do_query_selector(CallContext& ctx, bool all) {
    DomBindings* b = self_from(ctx);
    dom::NodeId scope = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!scope) return {};
    Completion c;
    std::string sel = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    bool valid = false;
    style::DynamicState dyn = b->current_dynamic_state();
    if (all) {
        auto ids = style::query_selector_all(b->document(), scope, sel, &valid, dyn);
        if (!valid)
            return ctx.vm.raise("SyntaxError", "'" + sel + "' is not a valid selector");
        std::vector<Value> out;
        out.reserve(ids.size());
        for (dom::NodeId id : ids) out.push_back(b->wrap_node(id));
        return Value(ctx.vm.new_array(std::move(out)));
    }
    dom::NodeId found = style::query_selector(b->document(), scope, sel, &valid, dyn);
    if (!valid)
        return ctx.vm.raise("SyntaxError", "'" + sel + "' is not a valid selector");
    return wrap_or_null(*b, found);
}

Value native_querySelector(CallContext& ctx) { return do_query_selector(ctx, false); }
Value native_querySelectorAll(CallContext& ctx) { return do_query_selector(ctx, true); }

Value native_matches(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    std::string sel = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    auto list = css::parse_selectors(sel);
    if (!list)
        return ctx.vm.raise("SyntaxError", "'" + sel + "' is not a valid selector");
    style::DynamicState dyn = b->current_dynamic_state();
    return Value(style::matching_specificity(b->document(), el, *list, dyn).has_value());
}

Value native_closest(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    std::string sel = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    auto list = css::parse_selectors(sel);
    if (!list)
        return ctx.vm.raise("SyntaxError", "'" + sel + "' is not a valid selector");
    style::DynamicState dyn = b->current_dynamic_state();
    for (dom::NodeId cur = el; cur; cur = b->document().parent(cur)) {
        if (b->document().node(cur).is_element() &&
            style::matching_specificity(b->document(), cur, *list, dyn)) {
            return b->wrap_node(cur);
        }
    }
    return Value(nullptr);
}

Value native_getElementsByTagName(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId scope = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!scope) return {};
    Completion c;
    std::string tag = util::to_ascii_lower(ctx.vm.to_utf8(ctx.arg(0), c));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    const bool is_doc = b->document().node(scope).is_document();
    std::vector<Value> out;
    for (dom::NodeId id : b->document().descendants(scope, is_doc)) {
        if (!b->document().node(id).is_element()) continue;
        if (tag == "*" || b->document().tag_name(id) == tag) out.push_back(b->wrap_node(id));
    }
    return Value(ctx.vm.new_array(std::move(out)));
}

Value native_getElementsByClassName(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId scope = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!scope) return {};
    Completion c;
    std::string cls = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    auto wanted = util::split_ascii_whitespace(cls);
    if (wanted.empty()) return Value(ctx.vm.new_array());
    const bool is_doc = b->document().node(scope).is_document();
    std::vector<Value> out;
    for (dom::NodeId id : b->document().descendants(scope, is_doc)) {
        if (!b->document().node(id).is_element()) continue;
        bool all = true;
        for (std::string_view w : wanted) {
            if (!b->document().has_class(id, w)) { all = false; break; }
        }
        if (all) out.push_back(b->wrap_node(id));
    }
    return Value(ctx.vm.new_array(std::move(out)));
}

// ---- Element attributes & reflected properties ----

Value native_getAttribute(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    std::string name = util::to_ascii_lower(ctx.vm.to_utf8(ctx.arg(0), c));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    auto v = b->document().get_attribute(el, name);
    return v ? ctx.vm.str(*v) : Value(nullptr);
}

Value native_setAttribute(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    std::string name = util::to_ascii_lower(ctx.vm.to_utf8(ctx.arg(0), c));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    std::string val = ctx.vm.to_utf8(ctx.arg(1), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (auto old = b->document().get_attribute(el, name); old && *old == val) return {};
    try {
        b->document().set_attribute(el, name, val);
    } catch (const std::invalid_argument& e) {
        return ctx.vm.raise("InvalidCharacterError", e.what());
    }
    notify_attribute_change(*b, el, name);
    return {};
}

Value native_removeAttribute(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    std::string name = util::to_ascii_lower(ctx.vm.to_utf8(ctx.arg(0), c));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (!b->document().has_attribute(el, name)) return {};
    b->document().remove_attribute(el, name);
    notify_attribute_change(*b, el, name);
    return {};
}

Value native_hasAttribute(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    std::string name = util::to_ascii_lower(ctx.vm.to_utf8(ctx.arg(0), c));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    return Value(b->document().has_attribute(el, name));
}

Value native_toggleAttribute(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    std::string name = util::to_ascii_lower(ctx.vm.to_utf8(ctx.arg(0), c));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    bool has = b->document().has_attribute(el, name);
    bool force_undef = ctx.args.size() < 2 || ctx.arg(1).is_undefined();
    bool target = force_undef ? !has : ctx.vm.to_boolean(ctx.arg(1));
    if (target == has) return Value(target);  // no state change
    if (target) b->document().set_attribute(el, name, "");
    else b->document().remove_attribute(el, name);
    notify_attribute_change(*b, el, name);
    return Value(target);
}

Value native_getAttributeNames(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    std::vector<Value> names;
    for (const auto& a : b->document().as_element(el)->attributes) names.push_back(ctx.vm.str(a.name));
    return Value(ctx.vm.new_array(std::move(names)));
}

Value native_attr_string_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    std::string attr = ctx.callee->props.find("\x01attr")->value.u.string->utf8;
    bool is_url = hid_bool(ctx.callee, "isURL");
    auto v = b->document().get_attribute(el, attr);
    if (!v) {
        if (attr == "value") return ctx.vm.str("");
        return ctx.vm.str("");
    }
    if (is_url) return ctx.vm.str_owned(b->resolve_url(*v));
    return ctx.vm.str(*v);
}

Value native_attr_string_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    std::string attr = ctx.callee->props.find("\x01attr")->value.u.string->utf8;
    Completion c;
    std::string val = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (auto old = b->document().get_attribute(el, attr); old && *old == val) return {};
    b->document().set_attribute(el, attr, val);
    notify_attribute_change(*b, el, attr);
    return {};
}

Value native_attr_bool_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    std::string attr = ctx.callee->props.find("\x01attr")->value.u.string->utf8;
    return Value(b->document().has_attribute(el, attr));
}

Value native_attr_bool_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    std::string attr = ctx.callee->props.find("\x01attr")->value.u.string->utf8;
    const bool want = ctx.vm.to_boolean(ctx.arg(0));
    const bool has = b->document().has_attribute(el, attr);
    if (want == has) return {};
    if (want) b->document().set_attribute(el, attr, "");
    else b->document().remove_attribute(el, attr);
    notify_attribute_change(*b, el, attr);
    return {};
}

Value native_tabIndex_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    auto v = b->document().get_attribute(el, "tabindex");
    if (v) {
        Completion c;
        double d = ctx.vm.to_number(ctx.vm.str(*v), c);
        if (c.kind != CompletionKind::kThrow && std::isfinite(d)) return Value(static_cast<double>(static_cast<int>(d)));
        ctx.vm.take_exception();
    }
    std::string_view tag = b->document().tag_name(el);
    bool nat = tag == "a" || tag == "button" || tag == "input" || tag == "select" ||
               tag == "textarea" || b->document().has_attribute(el, "contenteditable");
    return Value(nat ? 0.0 : -1.0);
}

Value native_tabIndex_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    int32_t n = ctx.vm.to_int32(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    b->document().set_attribute(el, "tabindex", std::to_string(n));
    b->notify_mutated();
    return {};
}

// ---- classList / style / dataset / innerHTML / geometry ----

Value native_tagName(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    return ctx.vm.str_owned(upper_ascii(b->document().tag_name(el)));
}

Value native_classList_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    return Value(b->get_class_list(el));
}

Value native_style_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    return Value(b->get_inline_style(el));
}

Value native_style_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    std::string css = ctx.arg(0).is_nullish() ? "" : ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (auto old = b->document().get_attribute(el, "style"); old && *old == css) return {};
    b->document().set_attribute(el, "style", css);
    b->notify_inline_style_mutated(el);
    return {};
}

Value native_dataset_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    return Value(b->get_dataset(el));
}

Value native_innerHTML_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    return ctx.vm.str_owned(serialize_children(b->document(), el));
}

Value native_innerHTML_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    Completion c;
    std::string html = ctx.arg(0).is_nullish() ? "" : ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    auto fresh = parse_fragment(b->document(), el, html);
    auto& doc = b->document();
    while (dom::NodeId c0 = doc.first_child(el)) doc.remove_child(el, c0);
    for (dom::NodeId n : fresh) doc.append_child(el, n);
    b->notify_mutated(DirtyHint::kLayout);
    return {};
}

Value native_outerHTML_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    return ctx.vm.str_owned(b->document().serialize_html(el));
}

Value native_outerHTML_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    auto& doc = b->document();
    dom::NodeId parent = doc.parent(el);
    if (!parent || doc.node(parent).is_document())
        return ctx.vm.raise("NoModificationAllowedError", "Cannot set outerHTML on root element");
    Completion c;
    std::string html = ctx.arg(0).is_nullish() ? "" : ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    auto fresh = parse_fragment(doc, parent, html);
    for (dom::NodeId n : fresh) doc.insert_before(parent, n, el);
    doc.remove_child(parent, el);
    b->notify_mutated(DirtyHint::kLayout);
    return {};
}

Object* build_rect_object(CallContext& ctx, const layout::Rect& r) {
    Object* o = ctx.vm.new_object(ctx.vm.builtins.object_proto);
    o->class_name = "DOMRect";
    auto put = [&](const char* k, double v) { o->props.set(k, Property{Value(v)}); };
    put("x", r.x);
    put("y", r.y);
    put("width", r.width);
    put("height", r.height);
    put("top", r.y);
    put("left", r.x);
    put("right", r.right());
    put("bottom", r.bottom());
    return o;
}

Value native_getBoundingClientRect(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    layout::Rect r = b->options().border_box_for ? b->options().border_box_for(el) : layout::Rect{};
    return Value(build_rect_object(ctx, r));
}

Value native_getClientRects(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    layout::Rect r = b->options().border_box_for ? b->options().border_box_for(el) : layout::Rect{};
    if (r.is_empty()) return Value(ctx.vm.new_array());
    return Value(ctx.vm.new_array({Value(build_rect_object(ctx, r))}));
}

Value native_element_focus(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    if (!b->document().is_ancestor(b->document().root(), el) || b->document().has_attribute(el, "disabled"))
        return {};
    b->focus_element(el);
    return {};
}

Value native_element_blur(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    if (b->active_element() == el) b->focus_element(dom::kNullNode);
    return {};
}

Value native_element_click(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    if (b->document().has_attribute(el, "disabled")) return {};
    Value w = b->wrap_node(el);
    if (hid_bool(w.as_object(), "clicking")) return {};
    set_hid(w.as_object(), "clicking", Value(true));
    b->activate_element(el, 0.0, 0.0, /*trusted=*/false);
    set_hid(w.as_object(), "clicking", Value(false));
    return {};
}

Value native_form_submit(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId el = b ? require_element(ctx, *b) : dom::kNullNode;
    if (!el) return {};
    DomEventInit init;
    init.bubbles = true;
    init.cancelable = true;
    b->dispatch_event(el, "submit", init);
    return {};
}

// ---- CharacterData / Text ----

Value native_char_length(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    dom::NodeId id = b ? require_node(ctx, *b) : dom::kNullNode;
    if (!id) return {};
    const dom::Node& n = b->document().node(id);
    std::string_view data = n.is_text() ? std::string_view(b->document().as_text(id)->data)
                          : n.is_comment() ? std::string_view(std::get<dom::CommentData>(n.data).data)
                                           : std::string_view{};
    return Value(static_cast<double>(js::utf8_to_u16(data).size()));
}

// ---- Document ----

Value native_docElement(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    for (dom::NodeId c : b->document().children(b->document().root())) {
        if (b->document().node(c).is_element()) return wrap_or_null(*b, c);
    }
    return Value(nullptr);
}

Value native_docHead(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    return b ? wrap_or_null(*b, find_first_element(b->document(), "head")) : Value(nullptr);
}

Value native_docBody_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return Value(nullptr);
    dom::NodeId body = find_first_element(b->document(), "body");
    if (!body) body = find_first_element(b->document(), "frameset");
    return wrap_or_null(*b, body);
}

Value native_docBody_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId new_body = b->unwrap_node(ctx.arg(0));
    if (!new_body || (b->document().tag_name(new_body) != "body" &&
                      b->document().tag_name(new_body) != "frameset")) {
        return ctx.vm.raise("HierarchyRequestError", "document.body must be a <body> element");
    }
    dom::NodeId old = find_first_element(b->document(), "body");
    auto& doc = b->document();
    if (!old) {
        dom::NodeId html = find_first_element(doc, "html");
        if (!html) return ctx.vm.raise("HierarchyRequestError", "No <html> element");
        doc.append_child(html, new_body);
    } else if (old != new_body) {
        dom::NodeId p = doc.parent(old);
        doc.insert_before(p, new_body, old);
        doc.remove_child(p, old);
    }
    b->notify_mutated(DirtyHint::kLayout);
    return {};
}

Value native_docTitle_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    return b ? ctx.vm.str_owned(b->title()) : Value{};
}

Value native_docTitle_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    Completion c;
    std::string s = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    b->set_title(s);
    return {};
}

Value native_docActiveElement(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return Value(nullptr);
    if (b->active_element()) return wrap_or_null(*b, b->active_element());
    return native_docBody_get(ctx);
}

Value native_getElementById(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return Value(nullptr);
    Completion c;
    std::string want = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (want.empty()) return Value(nullptr);
    for (dom::NodeId id : b->document().descendants(b->document().root(), false)) {
        if (b->document().node(id).is_element() && b->document().element_id(id) == want)
            return b->wrap_node(id);
    }
    return Value(nullptr);
}

Value native_createElement(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    Completion c;
    std::string tag = util::to_ascii_lower(ctx.vm.to_utf8(ctx.arg(0), c));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (tag.empty() || tag.find_first_of(" \t\n\r\f/>") != std::string::npos ||
        tag.find('\0') != std::string::npos)
        return ctx.vm.raise("InvalidCharacterError", "Invalid tag name '" + tag + "'");
    dom::NodeId el = b->document().create_element(tag);
    return b->wrap_node(el);
}

Value native_createTextNode(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    Completion c;
    std::string data = ctx.arg(0).is_undefined() ? "" : ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    return b->wrap_node(b->document().create_text(data));
}

Value native_createComment(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    Completion c;
    std::string data = ctx.arg(0).is_undefined() ? "" : ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    return b->wrap_node(b->document().create_comment(data));
}

// ---- DOMTokenList ----

Object* require_token_list(CallContext& ctx, DomBindings& b, dom::NodeId* el_out) {
    if (!ctx.this_val.is_object() || ctx.this_val.as_object()->host_kind != kHostClassList) {
        ctx.vm.raise("TypeError", "Illegal invocation on DOMTokenList");
        return nullptr;
    }
    dom::NodeId el = b.owner_of(ctx.this_val.as_object());
    if (!el) {
        ctx.vm.raise("TypeError", "Detached DOMTokenList");
        return nullptr;
    }
    *el_out = el;
    return ctx.this_val.as_object();
}

Value native_tl_length(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    return Value(static_cast<double>(class_tokens(b->document(), el).size()));
}

Value native_tl_value_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    auto a = b->document().get_attribute(el, "class");
    return ctx.vm.str(a ? *a : "");
}

Value native_tl_value_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    Completion c;
    std::string v = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    b->document().set_attribute(el, "class", v);
    b->notify_mutated();
    return {};
}

Value native_tl_item(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    Completion c;
    uint32_t idx = ctx.vm.to_uint32(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    auto toks = class_tokens(b->document(), el);
    return idx < toks.size() ? ctx.vm.str_owned(toks[idx]) : Value(nullptr);
}

Value native_tl_contains(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    Completion c;
    std::string t = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    auto toks = class_tokens(b->document(), el);
    return Value(std::find(toks.begin(), toks.end(), t) != toks.end());
}

Value native_tl_add(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    auto toks = class_tokens(b->document(), el);
    bool changed = false;
    Completion c;
    for (size_t i = 0; i < ctx.args.size(); ++i) {
        std::string t = ctx.vm.to_utf8(ctx.args[i], c);
        if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
        if (!valid_token(*b, t)) return {};
        if (std::find(toks.begin(), toks.end(), t) == toks.end()) {
            toks.push_back(std::move(t));
            changed = true;
        }
    }
    if (changed) write_class_tokens(*b, el, toks);
    return {};
}

Value native_tl_remove(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    auto toks = class_tokens(b->document(), el);
    size_t before = toks.size();
    Completion c;
    for (size_t i = 0; i < ctx.args.size(); ++i) {
        std::string t = ctx.vm.to_utf8(ctx.args[i], c);
        if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
        if (!valid_token(*b, t)) return {};
        std::erase(toks, t);
    }
    if (toks.size() != before) write_class_tokens(*b, el, toks);
    return {};
}

Value native_tl_toggle(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    Completion c;
    std::string t = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (!valid_token(*b, t)) return {};
    auto toks = class_tokens(b->document(), el);
    auto it = std::find(toks.begin(), toks.end(), t);
    bool has = it != toks.end();
    bool force_undef = ctx.args.size() < 2 || ctx.arg(1).is_undefined();
    bool want = force_undef ? !has : ctx.vm.to_boolean(ctx.arg(1));
    if (want && !has) {
        toks.push_back(t);
        write_class_tokens(*b, el, toks);
    } else if (!want && has) {
        toks.erase(it);
        write_class_tokens(*b, el, toks);
    }
    return Value(want);
}

Value native_tl_replace(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    Completion c;
    std::string old_t = ctx.vm.to_utf8(ctx.arg(0), c);
    std::string new_t = ctx.vm.to_utf8(ctx.arg(1), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (!valid_token(*b, old_t) || !valid_token(*b, new_t)) return {};
    auto toks = class_tokens(b->document(), el);
    auto it = std::find(toks.begin(), toks.end(), old_t);
    if (it == toks.end()) return Value(false);
    auto dup = std::find(toks.begin(), toks.end(), new_t);
    if (dup != toks.end() && dup != it) toks.erase(dup);
    it = std::find(toks.begin(), toks.end(), old_t);
    if (it != toks.end()) *it = new_t;
    write_class_tokens(*b, el, toks);
    return Value(true);
}

Value native_tl_toString(CallContext& ctx) { return native_tl_value_get(ctx); }

Value native_tl_values(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    if (!require_token_list(ctx, *b, &el)) return {};
    std::vector<Value> vals;
    for (auto& t : class_tokens(b->document(), el)) vals.push_back(ctx.vm.str_owned(t));
    return Value(ctx.vm.make_array_iterator(std::move(vals)));
}

// ---- CSSStyleDeclaration ----

Object* require_style_decl(CallContext& ctx, DomBindings& b, dom::NodeId* el_out, bool* computed) {
    if (!ctx.this_val.is_object() ||
        (ctx.this_val.as_object()->host_kind != kHostStyleDecl &&
         ctx.this_val.as_object()->host_kind != kHostComputedStyle)) {
        ctx.vm.raise("TypeError", "Illegal invocation on CSSStyleDeclaration");
        return nullptr;
    }
    Object* o = ctx.this_val.as_object();
    *computed = o->host_kind == kHostComputedStyle;
    dom::NodeId el = b.owner_of(o);
    if (!el) {
        ctx.vm.raise("TypeError", "Detached CSSStyleDeclaration");
        return nullptr;
    }
    *el_out = el;
    return o;
}

Value native_sd_length(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    bool computed = false;
    if (!require_style_decl(ctx, *b, &el, &computed)) return {};
    if (computed) return Value(0.0);
    std::unordered_set<std::string> seen;
    for (const auto& d : parse_inline_decls(b->document(), el)) seen.insert(decl_name(d));
    return Value(static_cast<double>(seen.size()));
}

Value native_sd_cssText_get(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    bool computed = false;
    if (!require_style_decl(ctx, *b, &el, &computed)) return {};
    if (computed) return ctx.vm.str("");
    return ctx.vm.str_owned(serialize_decls(parse_inline_decls(b->document(), el)));
}

Value native_sd_cssText_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    bool computed = false;
    if (!require_style_decl(ctx, *b, &el, &computed)) return {};
    if (computed) return {};
    Completion c;
    std::string v = ctx.arg(0).is_nullish() ? "" : ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (auto old = b->document().get_attribute(el, "style"); old && *old == v) return {};
    b->document().set_attribute(el, "style", v);
    b->notify_inline_style_mutated(el);
    return {};
}

Value native_sd_getPropertyValue(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    bool computed = false;
    if (!require_style_decl(ctx, *b, &el, &computed)) return {};
    Completion c;
    std::string name = util::to_ascii_lower(util::trim_ascii_whitespace(ctx.vm.to_utf8(ctx.arg(0), c)));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    return ctx.vm.str_owned(computed ? computed_css_value(*b, el, name)
                                     : inline_get_property(b->document(), el, name));
}

Value native_sd_getPropertyPriority(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    bool computed = false;
    if (!require_style_decl(ctx, *b, &el, &computed)) return {};
    if (computed) return ctx.vm.str("");
    Completion c;
    std::string name = util::to_ascii_lower(util::trim_ascii_whitespace(ctx.vm.to_utf8(ctx.arg(0), c)));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    std::string prio;
    inline_get_property(b->document(), el, name, &prio);
    return ctx.vm.str_owned(prio);
}

Value native_sd_setProperty(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    bool computed = false;
    if (!require_style_decl(ctx, *b, &el, &computed)) return {};
    if (computed) return {};
    Completion c;
    std::string name = util::to_ascii_lower(util::trim_ascii_whitespace(ctx.vm.to_utf8(ctx.arg(0), c)));
    std::string val = ctx.arg(1).is_undefined() ? "" : ctx.vm.to_utf8(ctx.arg(1), c);
    std::string prio = ctx.arg(2).is_undefined() ? "" : util::to_ascii_lower(ctx.vm.to_utf8(ctx.arg(2), c));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (!prio.empty() && prio != "important") return {};
    inline_set_property(*b, el, name, val, prio == "important");
    return {};
}

Value native_sd_removeProperty(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    bool computed = false;
    if (!require_style_decl(ctx, *b, &el, &computed)) return {};
    if (computed) return ctx.vm.str("");
    Completion c;
    std::string name = util::to_ascii_lower(util::trim_ascii_whitespace(ctx.vm.to_utf8(ctx.arg(0), c)));
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    return ctx.vm.str_owned(inline_remove_property(*b, el, name));
}

Value native_sd_item(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el;
    bool computed = false;
    if (!require_style_decl(ctx, *b, &el, &computed)) return {};
    if (computed) return ctx.vm.str("");
    Completion c;
    uint32_t idx = ctx.vm.to_uint32(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    std::unordered_set<std::string> seen;
    for (const auto& d : parse_inline_decls(b->document(), el)) {
        std::string n = decl_name(d);
        if (seen.insert(n).second) {
            if (idx == 0) return ctx.vm.str_owned(n);
            --idx;
        }
    }
    return ctx.vm.str("");
}

}  // namespace

// ---- CSSOM inline declaration helpers ----

std::vector<css::Declaration> parse_inline_decls(const dom::Document& doc, dom::NodeId el) {
    auto attr = doc.get_attribute(el, "style");
    if (!attr || attr->empty()) return {};
    return css::parse_inline_style(*attr);
}

std::string decl_name(const css::Declaration& d) {
    if (d.id == css::PropertyId::kCustomProperty) return d.custom_name;
    return std::string(css::spec_of(d.id).name);
}

std::string serialize_decls(const std::vector<css::Declaration>& decls) {
    // Last-wins deduplication while keeping declaration order of winning entries.
    std::vector<const css::Declaration*> kept;
    for (size_t i = 0; i < decls.size(); ++i) {
        std::string name = decl_name(decls[i]);
        bool shadowed = false;
        for (size_t j = i + 1; j < decls.size(); ++j) {
            if (same_decl_prop(decls[j], name)) {
                if (decls[j].important || !decls[i].important) { shadowed = true; break; }
            }
        }
        if (!shadowed) kept.push_back(&decls[i]);
    }
    std::string out;
    for (const auto* d : kept) {
        out += decl_name(*d) + ": " + cssom_value_string(d->value);
        if (d->important) out += " !important";
        out += "; ";
    }
    return out;
}

bool same_decl_prop(const css::Declaration& d, std::string_view kebab_name) {
    if (d.id == css::PropertyId::kCustomProperty) return d.custom_name == kebab_name;
    return css::spec_of(d.id).name == kebab_name;
}

bool is_known_css_property(std::string_view kebab_name) {
    if (kebab_name.size() > 2 && kebab_name.substr(0, 2) == "--") return true;
    if (css::find_property(kebab_name)) return true;
    return !expand_property_names(kebab_name).empty();
}

std::string inline_get_property(const dom::Document& doc, dom::NodeId el, std::string_view kebab_name,
                                std::string* priority_out) {
    if (priority_out) priority_out->clear();
    if (kebab_name.empty()) return {};
    auto decls = parse_inline_decls(doc, el);
    if (const auto* d = find_winning(decls, kebab_name)) {
        if (priority_out && d->important) *priority_out = "important";
        return cssom_value_string(d->value);
    }
    // Shorthand serialization: all longhands must be present with uniform priority.
    static const std::pair<std::string_view, std::array<std::string_view, 4>> kQuads[] = {
        {"margin", {"margin-top", "margin-right", "margin-bottom", "margin-left"}},
        {"padding", {"padding-top", "padding-right", "padding-bottom", "padding-left"}},
        {"border-width", {"border-top-width", "border-right-width", "border-bottom-width", "border-left-width"}},
        {"border-style", {"border-top-style", "border-right-style", "border-bottom-style", "border-left-style"}},
        {"border-color", {"border-top-color", "border-right-color", "border-bottom-color", "border-left-color"}},
    };
    for (const auto& [sh, sides] : kQuads) {
        if (kebab_name != sh) continue;
        std::array<std::string, 4> vals;
        int imp = -1;
        for (size_t i = 0; i < 4; ++i) {
            const auto* d = find_winning(decls, sides[i]);
            if (!d) return {};
            if (imp == -1) imp = d->important ? 1 : 0;
            else if (imp != (d->important ? 1 : 0)) return {};
            vals[i] = cssom_value_string(d->value);
        }
        if (priority_out && imp == 1) *priority_out = "important";
        return collapse_4sides(vals[0], vals[1], vals[2], vals[3]);
    }
    if (kebab_name == "border") {
        for (const char* suffix : {"width", "style", "color"}) {
            std::array<std::string, 4> vals;
            bool ok = true;
            for (size_t i = 0; i < 4; ++i) {
                const auto* d = find_winning(decls, std::string("border-") +
                    std::string(std::array<const char*, 4>{"top", "right", "bottom", "left"}[i]) + "-" + suffix);
                if (!d) { ok = false; break; }
                vals[i] = cssom_value_string(d->value);
            }
            if (!ok || vals[0] != vals[1] || vals[0] != vals[2] || vals[0] != vals[3]) return {};
        }
        auto w = inline_get_property(doc, el, "border-top-width");
        auto s = inline_get_property(doc, el, "border-top-style");
        auto c = inline_get_property(doc, el, "border-top-color");
        if (s == "none") return {};
        return w + " " + s + " " + c;
    }
    if (kebab_name == "background") return inline_get_property(doc, el, "background-color", priority_out);
    return {};
}

void inline_set_property(DomBindings& b, dom::NodeId el, std::string_view kebab_name,
                         std::string_view value, bool important) {
    if (kebab_name.empty() || kebab_name.find(':') != std::string_view::npos ||
        kebab_name.find(';') != std::string_view::npos)
        return;
    if (value.find(';') != std::string_view::npos) return;  // reject value injection
    std::string trimmed = std::string(util::trim_ascii_whitespace(value));
    if (trimmed.empty()) {
        inline_remove_property(b, el, kebab_name);
        return;
    }
    std::string probe = std::string(kebab_name) + ": " + trimmed;
    auto parsed = css::parse_inline_style(probe);
    if (parsed.empty()) return;  // invalid value: ignored per CSSOM

    auto existing = parse_inline_decls(b.document(), el);
    std::vector<css::Declaration> merged;
    merged.reserve(existing.size() + parsed.size());
    auto is_target = [&](const css::Declaration& d) {
        for (const auto& p : parsed) {
            if (d.id == p.id && (d.id != css::PropertyId::kCustomProperty || d.custom_name == p.custom_name))
                return true;
        }
        return false;
    };
    // An existing !important longhand blocks a normal-priority assignment to the same longhand.
    for (auto& p : parsed) {
        const css::Declaration* win = find_winning(existing, decl_name(p));
        if (win && win->important && !important) p.value = win->value;
        p.important = important || (win && win->important);
    }
    bool inserted = false;
    for (const auto& d : existing) {
        if (!is_target(d)) merged.push_back(d);
        else if (!inserted) {
            for (const auto& p : parsed) merged.push_back(p);
            inserted = true;
        }
    }
    if (!inserted) {
        for (const auto& p : parsed) merged.push_back(p);
    }
    std::string next = serialize_decls(merged);
    if (auto old = b.document().get_attribute(el, "style"); old && *old == next) return;
    b.document().set_attribute(el, "style", next);
    b.notify_inline_style_mutated(el);
}

std::string inline_remove_property(DomBindings& b, dom::NodeId el, std::string_view kebab_name) {
    std::string old = inline_get_property(b.document(), el, kebab_name);
    auto targets = expand_property_names(kebab_name);
    if (targets.empty() && css::find_property(kebab_name)) {
        css::Declaration d;
        d.id = css::find_property(kebab_name)->id;
        targets.push_back(d);
    }
    if (targets.empty() && kebab_name.size() > 2 && kebab_name.substr(0, 2) == "--") {
        css::Declaration d;
        d.id = css::PropertyId::kCustomProperty;
        d.custom_name = std::string(kebab_name);
        targets.push_back(d);
    }
    auto existing = parse_inline_decls(b.document(), el);
    std::vector<css::Declaration> kept;
    for (const auto& d : existing) {
        bool drop = false;
        for (const auto& t : targets) {
            if (d.id == t.id && (d.id != css::PropertyId::kCustomProperty || d.custom_name == t.custom_name)) {
                drop = true;
                break;
            }
        }
        if (!drop) kept.push_back(d);
    }
    std::string next = serialize_decls(kept);
    const auto prev = b.document().get_attribute(el, "style");
    if ((prev && *prev == next) || (!prev && next.empty())) return old;
    if (next.empty()) b.document().remove_attribute(el, "style");
    else b.document().set_attribute(el, "style", next);
    b.notify_inline_style_mutated(el);
    return old;
}

// ---- HTML fragment parsing / serialization ----

std::string serialize_children(const dom::Document& doc, dom::NodeId parent) {
    std::string out;
    for (dom::NodeId c : doc.children(parent)) out += doc.serialize_html(c);
    return out;
}

std::vector<dom::NodeId> parse_fragment(dom::Document& doc, dom::NodeId context_el,
                                        std::string_view html) {
    std::string_view tag = context_el && doc.node(context_el).is_element()
                               ? doc.tag_name(context_el)
                               : std::string_view("div");
    std::string prefix, suffix;
    std::vector<std::string_view> descend;
    if (tag == "tr") {
        prefix = "<table><tbody><tr>";
        suffix = "</tr></tbody></table>";
        descend = {"table", "tbody", "tr"};
    } else if (tag == "td" || tag == "th") {
        prefix = "<table><tbody><tr><td>";
        suffix = "</td></tr></tbody></table>";
        descend = {"table", "tbody", "tr", "td"};
    } else if (tag == "tbody" || tag == "thead" || tag == "tfoot") {
        prefix = "<table>";
        suffix = "</table>";
        descend = {"table", std::string(tag)};
    } else if (tag == "table") {
        prefix = "<table>";
        suffix = "</table>";
        descend = {"table"};
    }
    dom::Document tmp = html::parse_html(prefix + std::string(html) + suffix);
    dom::NodeId container = find_first_element(tmp, "body");
    for (std::string_view t : descend) {
        dom::NodeId next = dom::kNullNode;
        for (dom::NodeId c : tmp.children(container)) {
            if (tmp.node(c).is_element() && tmp.tag_name(c) == t) { next = c; break; }
        }
        if (!next) break;
        container = next;
    }
    if (!container) return {};
    std::vector<dom::NodeId> out;
    for (dom::NodeId c : tmp.children(container)) {
        if (tag == "html" || tag == "head" || tag == "body") {
            // Strip parser-inserted html/head/body skeleton when parsing into document structure.
            if (tmp.node(c).is_element() && (tmp.tag_name(c) == "html" || tmp.tag_name(c) == "head" ||
                                             tmp.tag_name(c) == "body"))
                continue;
        }
        dom::NodeId copy = clone_subtree_into(doc, tmp, c, true);
        if (copy) out.push_back(copy);
    }
    return out;
}

// ---- getComputedStyle serialization ----

std::string computed_css_value(DomBindings& b, dom::NodeId el, std::string_view kebab_name) {
    if (!b.options().computed_style_for) return {};
    const style::ComputedStyle* cs = b.options().computed_style_for(el);
    if (!cs) return {};
    using Display = style::Display;
    auto border_style_name = [](style::BorderStyle s) -> std::string_view {
        using BS = style::BorderStyle;
        switch (s) {
            case BS::kNone: return "none";
            case BS::kHidden: return "hidden";
            case BS::kSolid: return "solid";
            case BS::kDashed: return "dashed";
            case BS::kDotted: return "dotted";
            case BS::kDouble: return "double";
            case BS::kGroove: return "groove";
            case BS::kRidge: return "ridge";
            case BS::kInset: return "inset";
            case BS::kOutset: return "outset";
        }
        return "none";
    };
    if (kebab_name == "display") {
        switch (cs->display) {
            case Display::kBlock: return "block";
            case Display::kInline: return "inline";
            case Display::kInlineBlock: return "inline-block";
            case Display::kListItem: return "list-item";
            case Display::kNone: return "none";
        }
    }
    if (kebab_name == "color") return cssom_value_string(css::CssValue(cs->color));
    if (kebab_name == "background-color" || kebab_name == "background")
        return cssom_value_string(css::CssValue(cs->background_color));
    if (kebab_name == "font-size") return px_css(cs->font_size);
    if (kebab_name == "font-weight") return std::to_string(cs->font_weight);
    if (kebab_name == "font-style")
        return cs->font_style == style::FontStyle::kItalic ? "italic"
               : cs->font_style == style::FontStyle::kOblique ? "oblique" : "normal";
    if (kebab_name == "font-family") {
        std::string out;
        for (size_t i = 0; i < cs->font_families.size(); ++i) {
            if (i) out += ", ";
            out += cs->font_families[i];
        }
        return out;
    }
    if (kebab_name == "line-height") {
        using LH = style::LineHeight::Kind;
        if (cs->line_height.kind == LH::kNormal) return "normal";
        if (cs->line_height.kind == LH::kPx) return px_css(cs->line_height.value);
        return js::number_to_string(cs->line_height.value);
    }
    if (kebab_name == "text-align") {
        switch (cs->text_align) {
            case style::TextAlign::kLeft: return "left";
            case style::TextAlign::kRight: return "right";
            case style::TextAlign::kCenter: return "center";
            case style::TextAlign::kJustify: return "justify";
        }
    }
    if (kebab_name == "visibility") {
        return cs->visibility == style::Visibility::kVisible ? "visible"
               : cs->visibility == style::Visibility::kHidden ? "hidden" : "collapse";
    }
    if (kebab_name == "opacity") return js::number_to_string(cs->opacity);
    if (kebab_name == "box-sizing")
        return cs->box_sizing == style::BoxSizing::kBorderBox ? "border-box" : "content-box";
    if (kebab_name == "white-space") {
        switch (cs->white_space) {
            case style::WhiteSpace::kNormal: return "normal";
            case style::WhiteSpace::kPre: return "pre";
            case style::WhiteSpace::kNowrap: return "nowrap";
            case style::WhiteSpace::kPreWrap: return "pre-wrap";
            case style::WhiteSpace::kPreLine: return "pre-line";
        }
    }
    if (kebab_name == "width") return size_css(cs->width);
    if (kebab_name == "height") return size_css(cs->height);
    if (kebab_name == "min-width") return size_css(cs->min_width);
    if (kebab_name == "max-width") return size_css(cs->max_width);
    if (kebab_name == "min-height") return size_css(cs->min_height);
    if (kebab_name == "max-height") return size_css(cs->max_height);
    if (kebab_name == "margin-top") return size_css(cs->margin.top);
    if (kebab_name == "margin-right") return size_css(cs->margin.right);
    if (kebab_name == "margin-bottom") return size_css(cs->margin.bottom);
    if (kebab_name == "margin-left") return size_css(cs->margin.left);
    if (kebab_name == "padding-top") return size_css(cs->padding.top);
    if (kebab_name == "padding-right") return size_css(cs->padding.right);
    if (kebab_name == "padding-bottom") return size_css(cs->padding.bottom);
    if (kebab_name == "padding-left") return size_css(cs->padding.left);
    if (kebab_name == "border-top-width") return px_css(cs->border_width.top);
    if (kebab_name == "border-right-width") return px_css(cs->border_width.right);
    if (kebab_name == "border-bottom-width") return px_css(cs->border_width.bottom);
    if (kebab_name == "border-left-width") return px_css(cs->border_width.left);
    if (kebab_name == "border-top-style") return std::string(border_style_name(cs->border_style.top));
    if (kebab_name == "border-right-style") return std::string(border_style_name(cs->border_style.right));
    if (kebab_name == "border-bottom-style") return std::string(border_style_name(cs->border_style.bottom));
    if (kebab_name == "border-left-style") return std::string(border_style_name(cs->border_style.left));
    if (kebab_name == "border-top-color") return cssom_value_string(css::CssValue(cs->border_color.top));
    if (kebab_name == "border-right-color") return cssom_value_string(css::CssValue(cs->border_color.right));
    if (kebab_name == "border-bottom-color") return cssom_value_string(css::CssValue(cs->border_color.bottom));
    if (kebab_name == "border-left-color") return cssom_value_string(css::CssValue(cs->border_color.left));
    if (kebab_name.size() > 2 && kebab_name.substr(0, 2) == "--") {
        const auto& props = cs->custom_props();
        auto it = props.find(kebab_name);
        return it != props.end() ? css::value_to_string(it->second) : "";
    }
    return {};
}

// ---- Prototype wiring ----

void install_all_prototypes(DomBindings& b) {
    Object* et = b.event_target_proto_;
    Object* np = b.node_proto_;
    Object* ep = b.element_proto_;
    Object* cdp = b.character_data_proto_;
    Object* tp = b.text_proto_;
    Object* dp = b.document_proto_;
    Object* tlp = b.token_list_proto_;
    Object* sdp = b.style_decl_proto_;

    def_method(b, et, "addEventListener", native_addEventListener, 2);
    def_method(b, et, "removeEventListener", native_removeEventListener, 2);
    def_method(b, et, "dispatchEvent", native_dispatchEvent, 1);

    // Node
    def_acc(b, np, "nodeType", native_nodeType);
    def_acc(b, np, "nodeName", native_nodeName);
    def_acc(b, np, "nodeValue", native_nodeValue_get, native_nodeValue_set);
    def_acc(b, np, "textContent", native_textContent_get, native_textContent_set);
    def_acc(b, np, "parentNode", native_nav<NavRel::kParentNode>);
    def_acc(b, np, "parentElement", native_nav<NavRel::kParentElement>);
    def_acc(b, np, "firstChild", native_nav<NavRel::kFirstChild>);
    def_acc(b, np, "lastChild", native_nav<NavRel::kLastChild>);
    def_acc(b, np, "nextSibling", native_nav<NavRel::kNextSibling>);
    def_acc(b, np, "previousSibling", native_nav<NavRel::kPrevSibling>);
    def_acc(b, np, "firstElementChild", native_nav<NavRel::kFirstElementChild>);
    def_acc(b, np, "lastElementChild", native_nav<NavRel::kLastElementChild>);
    def_acc(b, np, "ownerDocument", native_nav<NavRel::kOwnerDocument>);
    def_acc(b, np, "childNodes", native_child_list<false>);
    def_acc(b, np, "children", native_child_list<true>);
    def_acc(b, np, "childElementCount", native_childElementCount);
    def_acc(b, np, "isConnected", native_isConnected);
    def_method(b, np, "contains", native_contains, 1);
    def_method(b, np, "appendChild", native_appendChild, 1);
    def_method(b, np, "insertBefore", native_insertBefore, 2);
    def_method(b, np, "removeChild", native_removeChild, 1);
    def_method(b, np, "replaceChild", native_replaceChild, 2);
    def_method(b, np, "remove", native_node_remove, 0);
    def_method(b, np, "cloneNode", native_cloneNode, 1);
    def_method(b, np, "append", native_splice<SpliceMode::kAppend>, 0);
    def_method(b, np, "prepend", native_splice<SpliceMode::kPrepend>, 0);
    def_method(b, np, "replaceChildren", native_splice<SpliceMode::kReplaceChildren>, 0);
    def_method(b, np, "before", native_splice<SpliceMode::kBefore>, 0);
    def_method(b, np, "after", native_splice<SpliceMode::kAfter>, 0);
    def_method(b, np, "replaceWith", native_splice<SpliceMode::kReplaceWith>, 0);

    // Element
    def_acc(b, ep, "tagName", native_tagName);
    def_acc(b, ep, "classList", native_classList_get);
    def_acc(b, ep, "style", native_style_get, native_style_set);
    def_acc(b, ep, "dataset", native_dataset_get);
    def_acc(b, ep, "innerHTML", native_innerHTML_get, native_innerHTML_set);
    def_acc(b, ep, "outerHTML", native_outerHTML_get, native_outerHTML_set);
    def_acc(b, ep, "tabIndex", native_tabIndex_get, native_tabIndex_set);
    auto reflect_str = [&](const char* prop, const char* attr, bool url = false) {
        Object* g = b.vm().new_native(std::string("get ") + prop, native_attr_string_get, 0, b.binding_handle());
        Object* s = b.vm().new_native(std::string("set ") + prop, native_attr_string_set, 1, b.binding_handle());
        g->props.set("\x01attr", Property{b.vm().str(attr)});
        s->props.set("\x01attr", Property{b.vm().str(attr)});
        set_hid(g, "isURL", Value(url));
        set_hid(s, "isURL", Value(url));
        ep->props.set(prop, Property{{}, g, s, static_cast<uint8_t>(js::kConfigurable | js::kEnumerable), true});
    };
    auto reflect_bool = [&](const char* prop, const char* attr) {
        Object* g = b.vm().new_native(std::string("get ") + prop, native_attr_bool_get, 0, b.binding_handle());
        Object* s = b.vm().new_native(std::string("set ") + prop, native_attr_bool_set, 1, b.binding_handle());
        g->props.set("\x01attr", Property{b.vm().str(attr)});
        s->props.set("\x01attr", Property{b.vm().str(attr)});
        ep->props.set(prop, Property{{}, g, s, static_cast<uint8_t>(js::kConfigurable | js::kEnumerable), true});
    };
    reflect_str("id", "id");
    reflect_str("className", "class");
    reflect_str("title", "title");
    reflect_str("name", "name");
    reflect_str("type", "type");
    reflect_str("value", "value");
    reflect_str("placeholder", "placeholder");
    reflect_str("alt", "alt");
    reflect_str("htmlFor", "for");
    reflect_str("href", "href", true);
    reflect_str("src", "src", true);
    reflect_bool("hidden", "hidden");
    reflect_bool("disabled", "disabled");
    reflect_bool("checked", "checked");
    reflect_bool("readOnly", "readonly");
    reflect_bool("required", "required");
    reflect_bool("multiple", "multiple");

    def_method(b, ep, "getAttribute", native_getAttribute, 1);
    def_method(b, ep, "setAttribute", native_setAttribute, 2);
    def_method(b, ep, "removeAttribute", native_removeAttribute, 1);
    def_method(b, ep, "hasAttribute", native_hasAttribute, 1);
    def_method(b, ep, "toggleAttribute", native_toggleAttribute, 1);
    def_method(b, ep, "getAttributeNames", native_getAttributeNames, 0);
    def_method(b, ep, "matches", native_matches, 1);
    def_method(b, ep, "webkitMatchesSelector", native_matches, 1);
    def_method(b, ep, "closest", native_closest, 1);
    def_method(b, ep, "getBoundingClientRect", native_getBoundingClientRect, 0);
    def_method(b, ep, "getClientRects", native_getClientRects, 0);
    def_method(b, ep, "focus", native_element_focus, 0);
    def_method(b, ep, "blur", native_element_blur, 0);
    def_method(b, ep, "click", native_element_click, 0);
    def_method(b, ep, "submit", native_form_submit, 0);
    def_method(b, ep, "requestSubmit", native_form_submit, 0);

    // Selectors on both Element and Document.
    for (Object* p : {ep, dp}) {
        def_method(b, p, "querySelector", native_querySelector, 1);
        def_method(b, p, "querySelectorAll", native_querySelectorAll, 1);
        def_method(b, p, "getElementsByTagName", native_getElementsByTagName, 1);
        def_method(b, p, "getElementsByClassName", native_getElementsByClassName, 1);
    }

    // Inline & IDL event handler properties on Element, Document and window.
    static constexpr std::string_view kEvents[] = {
        "onclick", "ondblclick", "onmousedown", "onmouseup", "onmousemove", "onmouseover",
        "onmouseout", "onmouseenter", "onmouseleave", "oncontextmenu", "onwheel",
        "oninput", "onchange", "onsubmit", "onreset", "onkeydown", "onkeyup", "onkeypress",
        "onfocus", "onblur", "onfocusin", "onfocusout", "onload", "onerror",
        "ondomcontentloaded", "onpopstate", "onhashchange", "onresize",
    };
    for (std::string_view ev : kEvents) {
        def_on_handler(b, ep, ev);
        def_on_handler(b, dp, ev);
        def_on_handler(b, b.window_object(), ev);
    }

    // CharacterData / Text / Comment
    def_acc(b, cdp, "data", native_nodeValue_get, native_nodeValue_set);
    def_acc(b, cdp, "length", native_char_length);
    def_acc(b, tp, "wholeText", native_nodeValue_get);

    // Document
    def_acc(b, dp, "documentElement", native_docElement);
    def_acc(b, dp, "head", native_docHead);
    def_acc(b, dp, "body", native_docBody_get, native_docBody_set);
    def_acc(b, dp, "title", native_docTitle_get, native_docTitle_set);
    def_acc(b, dp, "activeElement", native_docActiveElement);
    def_const(dp, "readyState", b.vm().str("loading"));
    def_const(dp, "defaultView", Value(b.window_object()));
    def_method(b, dp, "getElementById", native_getElementById, 1);
    def_method(b, dp, "createElement", native_createElement, 1);
    def_method(b, dp, "createElementNS", native_createElement, 2);
    def_method(b, dp, "createTextNode", native_createTextNode, 1);
    def_method(b, dp, "createComment", native_createComment, 1);

    // DOMTokenList
    def_acc(b, tlp, "length", native_tl_length);
    def_acc(b, tlp, "value", native_tl_value_get, native_tl_value_set);
    def_method(b, tlp, "item", native_tl_item, 1);
    def_method(b, tlp, "contains", native_tl_contains, 1);
    def_method(b, tlp, "add", native_tl_add, 1);
    def_method(b, tlp, "remove", native_tl_remove, 1);
    def_method(b, tlp, "toggle", native_tl_toggle, 1);
    def_method(b, tlp, "replace", native_tl_replace, 2);
    def_method(b, tlp, "toString", native_tl_toString, 0);
    def_method(b, tlp, "values", native_tl_values, 0);
    tlp->props.set("\x01Symbol.iterator",
                   Property{tlp->props.find("values")->value, nullptr, nullptr, js::kBuiltinAttrs, false});

    // CSSStyleDeclaration
    def_acc(b, sdp, "length", native_sd_length);
    def_acc(b, sdp, "cssText", native_sd_cssText_get, native_sd_cssText_set);
    def_method(b, sdp, "item", native_sd_item, 1);
    def_method(b, sdp, "getPropertyValue", native_sd_getPropertyValue, 1);
    def_method(b, sdp, "getPropertyPriority", native_sd_getPropertyPriority, 1);
    def_method(b, sdp, "setProperty", native_sd_setProperty, 2);
    def_method(b, sdp, "removeProperty", native_sd_removeProperty, 1);
}

}  // namespace toy::browser::dom_detail

// Internal helpers shared by src/browser/dom_bindings.cpp and dom_prototypes.cpp.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "toy/browser/dom_bindings.hpp"
#include "toy/css/parser.hpp"
#include "toy/css/property.hpp"
#include "toy/css/value.hpp"
#include "toy/util/string.hpp"

namespace toy::browser::dom_detail {

using js::CallContext;
using js::Completion;
using js::CompletionKind;
using js::Object;
using js::Property;
using js::Value;

inline std::string hid(std::string_view name) {
    // Single-allocation build (avoids const char* + string&& front-insert realloc
    // and a GCC 12 -O3 -Wrestrict false positive inside libstdc++ _M_replace).
    std::string out;
    out.reserve(name.size() + 1);
    out.push_back('\x01');
    out.append(name);
    return out;
}

inline DomBindings* self_from(CallContext& ctx) {
    if (ctx.closure_obj && ctx.closure_obj->host_ptr)
        return static_cast<DomBindings*>(ctx.closure_obj->host_ptr);
    if (ctx.this_val.is_object() && ctx.this_val.as_object()->host_ptr)
        return static_cast<DomBindings*>(ctx.this_val.as_object()->host_ptr);
    return nullptr;
}

inline Value get_hid(Object* o, std::string_view key) {
    if (!o) return {};
    const Property* p = o->props.find(hid(key));
    return p ? p->value : Value{};
}

inline void set_hid(Object* o, std::string_view key, Value v) {
    o->props.set(hid(key), Property{v, nullptr, nullptr, 0, false});
}

inline bool hid_bool(Object* o, std::string_view key) {
    Value v = get_hid(o, key);
    return v.is_bool() && v.u.boolean;
}

inline double hid_num(Object* o, std::string_view key, double fallback = 0.0) {
    Value v = get_hid(o, key);
    return v.is_number() ? v.u.number : fallback;
}

inline void def_method(DomBindings& b, Object* target, std::string_view name,
                       js::NativeFn fn, int length = 0) {
    Object* f = b.vm().new_native(std::string(name), fn, length, b.binding_handle());
    target->props.set(std::string(name), Property{Value(f), nullptr, nullptr, js::kBuiltinAttrs, false});
}

inline void def_acc(DomBindings& b, Object* target, std::string_view name,
                    js::NativeFn getter, js::NativeFn setter = nullptr,
                    uint8_t attrs = js::kConfigurable) {
    Object* g = getter ? b.vm().new_native("get " + std::string(name), getter, 0, b.binding_handle())
                       : nullptr;
    Object* s = setter ? b.vm().new_native("set " + std::string(name), setter, 1, b.binding_handle())
                       : nullptr;
    target->props.set(std::string(name), Property{{}, g, s, attrs, true});
}

inline void def_const(Object* target, std::string_view name, Value v) {
    target->props.set(std::string(name), Property{v, nullptr, nullptr, 0, false});
}

// Requires `this` to unwrap to a live node of this DomBindings; raises TypeError otherwise.
inline dom::NodeId require_node(CallContext& ctx, DomBindings& b) {
    dom::NodeId id = b.unwrap_node(ctx.this_val);
    if (!id) ctx.vm.raise("TypeError", "Illegal invocation: 'this' is not a DOM Node");
    return id;
}

inline dom::NodeId require_element(CallContext& ctx, DomBindings& b) {
    dom::NodeId id = require_node(ctx, b);
    if (id && !b.document().node(id).is_element()) {
        ctx.vm.raise("TypeError", "Illegal invocation: 'this' is not an Element");
        return dom::kNullNode;
    }
    return id;
}

inline std::string upper_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

inline dom::NodeId find_first_element(const dom::Document& doc, std::string_view tag) {
    for (dom::NodeId id : doc.descendants(doc.root(), true)) {
        if (doc.node(id).is_element() && doc.tag_name(id) == tag) return id;
    }
    return dom::kNullNode;
}

// ---- Inline style (CSSOM CSSStyleDeclaration backing) ----
std::vector<css::Declaration> parse_inline_decls(const dom::Document& doc, dom::NodeId el);
std::string decl_name(const css::Declaration& d);
std::string serialize_decls(const std::vector<css::Declaration>& decls);
bool same_decl_prop(const css::Declaration& d, std::string_view kebab_name);
std::string inline_get_property(const dom::Document& doc, dom::NodeId el, std::string_view kebab_name,
                                std::string* priority_out = nullptr);
// Returns true if `kebab_name` is a recognized CSS property or --custom property.
bool is_known_css_property(std::string_view kebab_name);
void inline_set_property(DomBindings& b, dom::NodeId el, std::string_view kebab_name,
                         std::string_view value, bool important);
std::string inline_remove_property(DomBindings& b, dom::NodeId el, std::string_view kebab_name);

// ---- HTML fragment parsing / serialization ----
std::string serialize_children(const dom::Document& doc, dom::NodeId parent);
// Parses `html` in the context of `context_el` and returns fresh (detached) nodes in doc.
std::vector<dom::NodeId> parse_fragment(dom::Document& doc, dom::NodeId context_el,
                                        std::string_view html);

// ---- Computed style serialization for getComputedStyle ----
std::string computed_css_value(DomBindings& b, dom::NodeId el, std::string_view kebab_name);

// Installs all prototypes & constructors (implemented in dom_prototypes.cpp).
void install_all_prototypes(DomBindings& b);

}  // namespace toy::browser::dom_detail

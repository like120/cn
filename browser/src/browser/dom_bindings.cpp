#include "toy/browser/dom_bindings.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_set>

#include "dom_internal.hpp"
#include "toy/net/url.hpp"

namespace toy::browser {

using dom_detail::def_acc;
using dom_detail::def_const;
using dom_detail::def_method;
using dom_detail::get_hid;
using dom_detail::hid;
using dom_detail::hid_bool;
using dom_detail::hid_num;
using dom_detail::self_from;
using dom_detail::set_hid;
using js::CallContext;
using js::Completion;
using js::CompletionKind;
using js::Object;
using js::Property;
using js::Value;

namespace {

bool event_default_bubbles(std::string_view type) {
    // Non-bubbling UI/focus/load events per UI Events & HTML Standard.
    return !(type == "focus" || type == "blur" || type == "load" || type == "error" ||
             type == "mouseenter" || type == "mouseleave" || type == "scroll" ||
             type == "unload" || type == "beforeunload");
}

bool event_default_cancelable(std::string_view type) {
    return type == "click" || type == "submit" || type == "keydown" || type == "keypress" ||
           type == "beforeinput" || type == "wheel" || type == "mousedown" ||
           type == "dblclick" || type == "contextmenu" || type == "beforeunload";
}

Value native_event_stopPropagation(CallContext& ctx) {
    if (ctx.this_val.is_object()) set_hid(ctx.this_val.as_object(), "stop", Value(true));
    return {};
}

Value native_event_stopImmediatePropagation(CallContext& ctx) {
    if (ctx.this_val.is_object()) {
        set_hid(ctx.this_val.as_object(), "stop", Value(true));
        set_hid(ctx.this_val.as_object(), "stopNow", Value(true));
    }
    return {};
}

Value native_event_preventDefault(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return {};
    Object* ev = ctx.this_val.as_object();
    if (hid_bool(ev, "passive")) return {};
    if (hid_bool(ev, "cancelable")) set_hid(ev, "defaultPrevented", Value(true));
    return {};
}

Value native_event_composedPath(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return Value(ctx.vm.new_array());
    Value p = get_hid(ctx.this_val.as_object(), "path");
    if (hid_bool(ctx.this_val.as_object(), "dispatching") && p.is_object())
        return Value(ctx.vm.new_array(p.as_object()->as_array()->elems));
    return Value(ctx.vm.new_array());
}

Value native_event_get_hid_prop(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return {};
    const auto& name = ctx.callee->props.find("\x01prop")->value.u.string->utf8;
    return get_hid(ctx.this_val.as_object(), name);
}

Value native_event_returnValue_get(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return Value(true);
    return Value(!hid_bool(ctx.this_val.as_object(), "defaultPrevented"));
}

Value native_event_returnValue_set(CallContext& ctx) {
    if (!ctx.vm.to_boolean(ctx.arg(0))) native_event_preventDefault(ctx);
    return {};
}

Value native_event_cancelBubble_get(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return Value(false);
    return Value(hid_bool(ctx.this_val.as_object(), "stop"));
}

Value native_event_cancelBubble_set(CallContext& ctx) {
    if (ctx.this_val.is_object() && ctx.vm.to_boolean(ctx.arg(0)))
        set_hid(ctx.this_val.as_object(), "stop", Value(true));
    return {};
}

Value native_event_ctor(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    if (ctx.new_target.is_undefined())
        return ctx.vm.raise("TypeError", "Event constructor requires 'new'");
    Completion c;
    std::string type = ctx.arg(0).is_undefined() ? "" : ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    DomEventInit init;
    init.bubbles = event_default_bubbles(type);
    init.cancelable = event_default_cancelable(type);
    Value opts = ctx.arg(1);
    if (opts.is_object()) {
        Value bv = ctx.vm.get_prop(opts, "bubbles", c);
        if (!bv.is_undefined()) init.bubbles = ctx.vm.to_boolean(bv);
        Value cv = ctx.vm.get_prop(opts, "cancelable", c);
        if (!cv.is_undefined()) init.cancelable = ctx.vm.to_boolean(cv);
        auto num = [&](const char* k, double& dst) {
            Value v = ctx.vm.get_prop(opts, k, c);
            if (!v.is_undefined()) dst = ctx.vm.to_number(v, c);
        };
        num("clientX", init.client_x);
        num("clientY", init.client_y);
        double det = static_cast<double>(init.detail);
        double btn = static_cast<double>(init.button);
        num("detail", det);
        num("button", btn);
        init.detail = static_cast<int>(det);
        init.button = static_cast<int>(btn);
        Value kv = ctx.vm.get_prop(opts, "key", c);
        if (kv.is_string()) init.key = kv.u.string->utf8;
        Value codev = ctx.vm.get_prop(opts, "code", c);
        if (codev.is_string()) init.code = codev.u.string->utf8;
    }
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    Object* ev = b->make_event(type, init);
    if (opts.is_object() && ctx.callee && ctx.callee->class_name == "CustomEvent") {
        Value d = ctx.vm.get_prop(opts, "detail", c);
        ev->props.set("detail", Property{d, nullptr, nullptr, js::kConfigurable, false});
    }
    return Value(ev);
}

Value native_location_toString(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return {};
    Value h = get_hid(ctx.this_val.as_object(), "href");
    return h.is_string() ? h : ctx.vm.str("");
}

Value native_location_assign(CallContext& ctx, bool replace) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    if (!ctx.this_val.is_object()) return {};
    Completion c;
    std::string href = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (replace) set_hid(ctx.this_val.as_object(), "replaceNext", Value(true));
    std::string resolved = b->resolve_url(href);
    if (b->options().on_navigate) b->options().on_navigate(resolved);
    else b->set_url(resolved);
    return {};
}

Value native_location_assign_fn(CallContext& ctx) { return native_location_assign(ctx, false); }
Value native_location_replace_fn(CallContext& ctx) { return native_location_assign(ctx, true); }

Value native_location_reload(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    if (b->options().on_navigate) b->options().on_navigate(b->options().url);
    return {};
}

Value native_location_href_get(CallContext& ctx) {
    return get_hid(ctx.this_val.as_object(), "href");
}

Value native_location_href_set(CallContext& ctx) {
    return native_location_assign(ctx, false);
}

Value native_location_hash_set(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b || !ctx.this_val.is_object()) return {};
    Completion c;
    std::string frag = ctx.vm.to_utf8(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    Value cur = get_hid(ctx.this_val.as_object(), "href");
    std::string base = cur.is_string() ? cur.u.string->utf8 : b->options().url;
    if (auto pos = base.find('#'); pos != std::string::npos) base.erase(pos);
    if (!frag.empty() && frag[0] != '#') frag.insert(frag.begin(), '#');
    std::string next = base + frag;
    if (b->options().on_navigate) b->options().on_navigate(next);
    else b->set_url(next);
    return {};
}

Value native_history_go(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    Completion c;
    int delta = ctx.arg(0).is_undefined() ? 0 : ctx.vm.to_int32(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
    if (b->options().on_history_go && delta != 0) b->options().on_history_go(delta);
    return {};
}
Value native_history_back(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (b && b->options().on_history_go) b->options().on_history_go(-1);
    return {};
}
Value native_history_forward(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (b && b->options().on_history_go) b->options().on_history_go(1);
    return {};
}

Value native_history_pushState(CallContext& ctx, bool replace) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    Completion c;
    Value state = ctx.arg(0);
    std::string resolved = b->options().url;
    Value url_arg = ctx.arg(2);
    if (!url_arg.is_undefined() && !url_arg.is_null()) {
        std::string href = ctx.vm.to_utf8(url_arg, c);
        if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
        resolved = b->resolve_url(href);
    }
    b->set_url(resolved);
    if (b->options().on_push_state) b->options().on_push_state(state, resolved, replace);
    else b->set_history_state(state, replace ? 1 : 2);
    return {};
}

Value native_history_pushState_fn(CallContext& ctx) { return native_history_pushState(ctx, false); }
Value native_history_replaceState_fn(CallContext& ctx) { return native_history_pushState(ctx, true); }

Value native_performance_now(CallContext& ctx) {
    return Value(ctx.vm.now_ms());
}

Value native_getComputedStyle(CallContext& ctx) {
    DomBindings* b = self_from(ctx);
    if (!b) return {};
    dom::NodeId el = b->unwrap_node(ctx.arg(0));
    if (!el || !b->document().node(el).is_element())
        return ctx.vm.raise("TypeError", "getComputedStyle requires an Element");
    return Value(b->make_computed_style(el));
}

}  // namespace

void DomBindings::keep_root(Object* o) {
    std::string key = std::to_string(next_root_slot_++);
    key.insert(key.begin(), 'r');
    roots_holder_->props.set(std::move(key), Property{Value(o), nullptr, nullptr, 0, false});
}

Object* DomBindings::make_computed_style(dom::NodeId el) {
    Object* o = wrap_aux(el, kHostComputedStyle, "computedStyle", style_decl_proto_);
    if (o) o->class_name = "CSSStyleDeclaration";
    return o;
}

void DomBindings::set_history_state(Value state, int length) {
    if (!history_obj_) return;
    set_hid(history_obj_, "state", state);
    set_hid(history_obj_, "length", Value(static_cast<double>(length)));
}

Value DomBindings::history_state() const {
    return history_obj_ ? get_hid(history_obj_, "state") : Value{};
}

// ---- Name conversion helpers ----

std::string camel_to_kebab(std::string_view name) {
    if (name == "cssFloat") return "float";
    std::string out;
    out.reserve(name.size() + 4);
    size_t i = 0;
    // WebKit/Blink vendor prefix: WebkitTransform -> -webkit-transform; msTransform -> -ms-transform
    if (name.size() > 6 && name.substr(0, 6) == "Webkit") {
        out += "-webkit";
        i = 6;
    } else if (name.size() > 2 && name.substr(0, 2) == "ms") {
        out += "-ms";
        i = 2;
    }
    for (; i < name.size(); ++i) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') {
            if (!out.empty() && out.back() != '-') out.push_back('-');
            else if (out.empty() && i > 0) out.push_back('-');
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string kebab_to_camel(std::string_view name) {
    if (name == "float") return "cssFloat";
    std::string out;
    out.reserve(name.size());
    bool upper_next = false;
    size_t start = 0;
    if (!name.empty() && name[0] == '-') {
        if (name.size() > 1 && name[1] == '-') {
            return std::string(name);  // custom property: preserved verbatim
        }
        start = 1;  // vendor prefix: -webkit-transform -> webkitTransform
    }
    for (size_t i = start; i < name.size(); ++i) {
        char c = name[i];
        if (c == '-') {
            upper_next = true;
            continue;
        }
        if (upper_next && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        upper_next = false;
        out.push_back(c);
    }
    return out;
}

std::string dataset_key_to_attr(std::string_view key, bool* valid) {
    bool ok = true;
    std::string out = "data-";
    for (size_t i = 0; i < key.size(); ++i) {
        char c = key[i];
        if (c == '-' && i + 1 < key.size() && key[i + 1] >= 'a' && key[i + 1] <= 'z') {
            ok = false;  // "-" followed by lowercase is reserved in dataset keys
        }
        if (c >= 'A' && c <= 'Z') {
            out.push_back('-');
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(c);
        }
    }
    if (valid) *valid = ok;
    return out;
}

std::optional<std::string> attr_to_dataset_key(std::string_view attr_name) {
    if (attr_name.size() <= 5 || attr_name.substr(0, 5) != "data-") return std::nullopt;
    std::string out;
    for (size_t i = 5; i < attr_name.size(); ++i) {
        char c = attr_name[i];
        if (c == '-' && i + 1 < attr_name.size() && attr_name[i + 1] >= 'a' && attr_name[i + 1] <= 'z') {
            out.push_back(static_cast<char>(attr_name[++i] - 'a' + 'A'));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// ---- DomBindings lifecycle ----

DomBindings::DomBindings(js::Vm& vm, dom::Document& doc, DomBindingsOptions opts)
    : vm_(vm), doc_(doc), opts_(std::move(opts)) {
    js::Vm::DepthGuard dg(vm_);
    roots_holder_ = vm_.new_object(nullptr);
    roots_holder_->class_name = "DomBindingRoots";
    vm_.add_root_object(roots_holder_);

    binding_handle_ = vm_.new_object(nullptr);
    binding_handle_->host_ptr = this;
    keep_root(binding_handle_);

    window_ = vm_.global_object();
    install_prototypes();

    document_obj_ = wrap_node(doc_.root()).as_object();
    install_window();
    update_location_object(opts_.url);
    set_ready_state("loading");

    vm_.host_get_hook = [this](js::Vm&, Object* o, std::string_view k, Value* out) {
        return host_get(o, k, out);
    };
    vm_.host_set_hook = [this](js::Vm&, Object* o, const std::string& k, Value v) {
        return host_set(o, k, v);
    };
    vm_.host_keys_hook = [this](js::Vm&, Object* o, bool enum_only) {
        return host_keys(o, enum_only);
    };
}

DomBindings::~DomBindings() {
    if (vm_.host_get_hook) vm_.host_get_hook = nullptr;
    if (vm_.host_set_hook) vm_.host_set_hook = nullptr;
    if (vm_.host_keys_hook) vm_.host_keys_hook = nullptr;
    if (binding_handle_) binding_handle_->host_ptr = nullptr;
    for (auto& [idx, info] : wrappers_) {
        (void)idx;
        if (info.obj) info.obj->host_ptr = nullptr;
    }
    if (roots_holder_) vm_.remove_root_object(roots_holder_);
}

Object* DomBindings::make_proto(std::string_view class_name, Object* parent) {
    Object* p = vm_.new_object(parent);
    p->class_name = std::string(class_name);
    p->host_ptr = this;
    keep_root(p);
    return p;
}

void DomBindings::install_prototypes() {
    Object* obj_proto = vm_.builtins.object_proto;
    event_target_proto_ = make_proto("EventTarget", obj_proto);
    node_proto_ = make_proto("Node", event_target_proto_);
    element_proto_ = make_proto("Element", node_proto_);
    character_data_proto_ = make_proto("CharacterData", node_proto_);
    text_proto_ = make_proto("Text", character_data_proto_);
    comment_proto_ = make_proto("Comment", character_data_proto_);
    document_proto_ = make_proto("Document", node_proto_);
    event_proto_ = make_proto("Event", obj_proto);
    token_list_proto_ = make_proto("DOMTokenList", obj_proto);
    style_decl_proto_ = make_proto("CSSStyleDeclaration", obj_proto);
    dataset_proto_ = make_proto("DOMStringMap", obj_proto);

    // Event methods & accessors.
    def_method(*this, event_proto_, "stopPropagation", native_event_stopPropagation, 0);
    def_method(*this, event_proto_, "stopImmediatePropagation", native_event_stopImmediatePropagation, 0);
    def_method(*this, event_proto_, "preventDefault", native_event_preventDefault, 0);
    def_method(*this, event_proto_, "composedPath", native_event_composedPath, 0);
    auto def_ev_ro = [&](std::string_view pub, std::string_view internal) {
        Object* g = vm_.new_native("get " + std::string(pub), native_event_get_hid_prop, 0, binding_handle_);
        g->props.set("\x01prop", Property{vm_.str(internal)});
        event_proto_->props.set(std::string(pub), Property{{}, g, nullptr, js::kConfigurable, true});
    };
    def_ev_ro("type", "type");
    def_ev_ro("target", "target");
    def_ev_ro("srcElement", "target");
    def_ev_ro("currentTarget", "currentTarget");
    def_ev_ro("eventPhase", "eventPhase");
    def_ev_ro("bubbles", "bubbles");
    def_ev_ro("cancelable", "cancelable");
    def_ev_ro("defaultPrevented", "defaultPrevented");
    def_ev_ro("isTrusted", "isTrusted");
    def_ev_ro("timeStamp", "timeStamp");
    def_ev_ro("clientX", "clientX");
    def_ev_ro("clientY", "clientY");
    def_ev_ro("pageX", "clientX");
    def_ev_ro("pageY", "clientY");
    def_ev_ro("button", "button");
    def_ev_ro("buttons", "buttons");
    def_ev_ro("detail", "detail");
    def_ev_ro("key", "key");
    def_ev_ro("code", "code");
    def_acc(*this, event_proto_, "returnValue", native_event_returnValue_get, native_event_returnValue_set);
    def_acc(*this, event_proto_, "cancelBubble", native_event_cancelBubble_get, native_event_cancelBubble_set);
    def_const(event_proto_, "NONE", Value(0.0));
    def_const(event_proto_, "CAPTURING_PHASE", Value(1.0));
    def_const(event_proto_, "AT_TARGET", Value(2.0));
    def_const(event_proto_, "BUBBLING_PHASE", Value(3.0));

    dom_detail::install_all_prototypes(*this);
}

void DomBindings::install_window() {
    // window === globalThis; attach EventTarget methods directly on the global object.
    for (const char* m : {"addEventListener", "removeEventListener", "dispatchEvent"}) {
        const Property* p = event_target_proto_->props.find(m);
        if (p) window_->props.set(m, *p);
    }
    def_const(window_, "window", Value(window_));
    def_const(window_, "self", Value(window_));
    def_const(window_, "top", Value(window_));
    def_const(window_, "parent", Value(window_));
    window_->props.set("document", Property{Value(document_obj_), nullptr, nullptr, js::kBuiltinAttrs, false});

    location_obj_ = vm_.new_object(vm_.builtins.object_proto);
    location_obj_->class_name = "Location";
    location_obj_->host_ptr = this;
    keep_root(location_obj_);
    window_->props.set("location",
                       Property{Value(location_obj_), nullptr, nullptr, js::kConfigurable, false});
    document_obj_->props.set("location",
                             Property{Value(location_obj_), nullptr, nullptr, js::kConfigurable, false});

    history_obj_ = vm_.new_object(vm_.builtins.object_proto);
    history_obj_->class_name = "History";
    history_obj_->host_ptr = this;
    keep_root(history_obj_);
    set_hid(history_obj_, "length", Value(1.0));
    set_hid(history_obj_, "state", Value{});
    def_acc(*this, history_obj_, "state",
            +[](CallContext& ctx) -> Value {
                if (!ctx.this_val.is_object()) return Value(nullptr);
                Value v = get_hid(ctx.this_val.as_object(), "state");
                return v.is_undefined() ? Value(nullptr) : v;
            });
    def_acc(*this, history_obj_, "length",
            +[](CallContext& ctx) -> Value {
                if (!ctx.this_val.is_object()) return Value(0.0);
                return Value(hid_num(ctx.this_val.as_object(), "length", 1.0));
            });
    def_method(*this, history_obj_, "back", native_history_back, 0);
    def_method(*this, history_obj_, "forward", native_history_forward, 0);
    def_method(*this, history_obj_, "go", native_history_go, 1);
    def_method(*this, history_obj_, "pushState", native_history_pushState_fn, 3);
    def_method(*this, history_obj_, "replaceState", native_history_replaceState_fn, 3);
    window_->props.set("history", Property{Value(history_obj_), nullptr, nullptr, js::kConfigurable, false});

    Object* nav = vm_.new_object(vm_.builtins.object_proto);
    nav->class_name = "Navigator";
    keep_root(nav);
    def_const(nav, "userAgent", vm_.str("ToyBrowser/1.0 (Phase 8; C++20)"));
    def_const(nav, "language", vm_.str("en-US"));
    def_const(nav, "platform", vm_.str("toy"));
    def_const(nav, "onLine", Value(true));
    window_->props.set("navigator", Property{Value(nav), nullptr, nullptr, js::kConfigurable, false});

    Object* perf = vm_.new_object(vm_.builtins.object_proto);
    perf->class_name = "Performance";
    keep_root(perf);
    def_method(*this, perf, "now", native_performance_now, 0);
    window_->props.set("performance", Property{Value(perf), nullptr, nullptr, js::kConfigurable, false});

    window_->props.set("innerWidth", Property{Value(opts_.viewport_width)});
    window_->props.set("innerHeight", Property{Value(opts_.viewport_height)});
    def_method(*this, window_, "getComputedStyle", native_getComputedStyle, 1);

    auto make_ctor = [&](std::string_view name, Object* proto, bool constructable = false) {
        Object* c = vm_.new_native(std::string(name), native_event_ctor,
                                   constructable ? 1 : 0, binding_handle_, constructable);
        c->class_name = std::string(name);
        c->prototype = vm_.builtins.function_proto;
        c->props.set("prototype", Property{Value(proto), nullptr, nullptr, 0, false});
        proto->props.set("constructor", Property{Value(c), nullptr, nullptr, js::kBuiltinAttrs, false});
        window_->props.set(std::string(name),
                           Property{Value(c), nullptr, nullptr, js::kBuiltinAttrs, false});
        return c;
    };
    Object* evc = make_ctor("Event", event_proto_, true);
    (void)evc;
    Object* me = make_ctor("MouseEvent", event_proto_, true);
    Object* ke = make_ctor("KeyboardEvent", event_proto_, true);
    Object* uie = make_ctor("UIEvent", event_proto_, true);
    (void)me; (void)ke; (void)uie;
    Object* ce = make_ctor("CustomEvent", event_proto_, true);
    ce->class_name = "CustomEvent";

    auto node_c = make_ctor("Node", node_proto_);
    for (auto [n, v] : std::initializer_list<std::pair<const char*, double>>{
             {"ELEMENT_NODE", 1}, {"TEXT_NODE", 3}, {"COMMENT_NODE", 8}, {"DOCUMENT_NODE", 9}}) {
        def_const(node_c, n, Value(v));
        def_const(node_proto_, n, Value(v));
    }
    Object* elem_c = make_ctor("Element", element_proto_);
    (void)elem_c;
    make_ctor("HTMLElement", element_proto_);
    make_ctor("Document", document_proto_);
    make_ctor("Text", text_proto_);
    make_ctor("Comment", comment_proto_);
    make_ctor("DOMTokenList", token_list_proto_);
    make_ctor("CSSStyleDeclaration", style_decl_proto_);
}

void DomBindings::update_location_object(const std::string& url) {
    auto set_str = [&](const char* k, std::string_view v) {
        if (std::string_view(k) == "hash") set_hid(location_obj_, "hash", vm_.str(v));
        else location_obj_->props.set(k, Property{vm_.str(v), nullptr, nullptr, js::kConfigurable, false});
    };
    set_hid(location_obj_, "href", vm_.str(url));
    def_acc(*this, location_obj_, "href", native_location_href_get, native_location_href_set,
            js::kConfigurable | js::kEnumerable);
    if (auto u = net::parse_url(url); u && u->valid()) {
        set_str("protocol", u->scheme + ":");
        set_str("host", u->host_header());
        set_str("hostname", u->host);
        bool default_port = (u->scheme == "http" && (u->port == 0 || u->port == 80)) ||
                            (u->scheme == "https" && (u->port == 0 || u->port == 443));
        set_str("port", (u->port && !default_port) ? std::to_string(u->port) : "");
        set_str("pathname", u->path.empty() ? "/" : u->path);
        set_str("search", u->has_query ? "?" + u->query : "");
        set_str("hash", u->has_fragment ? "#" + u->fragment : "");
        set_str("origin", u->scheme == "file" ? "null"
                                              : u->scheme + "://" + u->host_header());
    } else {
        set_str("protocol", url == "about:blank" ? "about:" : "");
        set_str("host", "");
        set_str("hostname", "");
        set_str("port", "");
        set_str("pathname", url == "about:blank" ? "blank" : url);
        set_str("search", "");
        set_str("hash", "");
        set_str("origin", "null");
    }
    // hash setter navigates/scrolls without full reload.
    Object* hash_get = vm_.new_native(
        "get hash", +[](CallContext& ctx) -> Value {
            if (!ctx.this_val.is_object()) return ctx.vm.str("");
            Value v = get_hid(ctx.this_val.as_object(), "hash");
            return v.is_string() ? v : ctx.vm.str("");
        }, 0, binding_handle_);
    Object* hash_set = vm_.new_native("set hash", native_location_hash_set, 1, binding_handle_);
    location_obj_->props.set("hash",
                             Property{{}, hash_get, hash_set,
                                      static_cast<uint8_t>(js::kConfigurable | js::kEnumerable), true});
    def_method(*this, location_obj_, "assign", native_location_assign_fn, 1);
    def_method(*this, location_obj_, "replace", native_location_replace_fn, 1);
    def_method(*this, location_obj_, "reload", native_location_reload, 0);
    def_method(*this, location_obj_, "toString", native_location_toString, 0);

    document_obj_->props.set("URL", Property{vm_.str(url), nullptr, nullptr, js::kConfigurable, false});
    document_obj_->props.set("documentURI",
                             Property{vm_.str(url), nullptr, nullptr, js::kConfigurable, false});
}

void DomBindings::set_url(const std::string& url) {
    js::Vm::DepthGuard dg(vm_);
    opts_.url = url;
    update_location_object(url);
}

void DomBindings::set_ready_state(std::string_view state) {
    document_obj_->props.set("readyState",
                             Property{vm_.str(state), nullptr, nullptr, js::kConfigurable, false});
}

std::string DomBindings::title() const {
    dom::NodeId t = dom_detail::find_first_element(doc_, "title");
    return t ? doc_.text_content(t) : std::string{};
}

void DomBindings::set_title(std::string_view text) {
    dom::NodeId t = dom_detail::find_first_element(doc_, "title");
    if (!t) {
        dom::NodeId head = dom_detail::find_first_element(doc_, "head");
        if (!head) {
            dom::NodeId html = dom_detail::find_first_element(doc_, "html");
            if (!html) html = doc_.root();
            head = doc_.create_element("head");
            try {
                doc_.insert_before(html, head, doc_.first_child(html));
            } catch (const std::invalid_argument&) {
                doc_.append_child(doc_.root(), head);
            }
        }
        t = doc_.create_element("title");
        doc_.append_child(head, t);
    }
    doc_.set_text_content(t, text);
    notify_mutated();
}

void DomBindings::notify_mutated(DirtyHint hint) {
    if (opts_.on_mutated) opts_.on_mutated(hint);
}

void DomBindings::notify_inline_style_mutated(dom::NodeId el) {
    if (opts_.on_inline_style_mutated) opts_.on_inline_style_mutated(el);
    else notify_mutated(DirtyHint::kStyle);
}

std::string DomBindings::resolve_url(std::string_view href) const {
    std::string base_str = opts_.url;
    for (dom::NodeId id : doc_.descendants(doc_.root(), true)) {
        if (doc_.node(id).is_element() && doc_.tag_name(id) == "base") {
            if (auto h = doc_.get_attribute(id, "href")) {
                if (auto b0 = net::parse_url(base_str)) {
                    if (auto bu = net::resolve_url(*b0, *h)) base_str = bu->serialize();
                }
            }
            break;
        }
    }
    if (auto base = net::parse_url(base_str)) {
        if (auto u = net::resolve_url(*base, href)) return u->serialize();
    }
    if (auto u = net::parse_url(href)) return u->serialize();
    return std::string(href);
}

// ---- Node & auxiliary wrappers ----

Value DomBindings::wrap_node(dom::NodeId id) {
    if (!id || !doc_.is_valid(id)) return {};
    auto it = wrappers_.find(id.index);
    if (it != wrappers_.end() && it->second.id == id) return Value(it->second.obj);

    const dom::Node& n = doc_.node(id);
    Object* proto = element_proto_;
    std::string cls = "Element";
    if (n.is_document()) {
        proto = document_proto_;
        cls = "Document";
    } else if (n.is_text()) {
        proto = text_proto_;
        cls = "Text";
    } else if (n.is_comment()) {
        proto = comment_proto_;
        cls = "Comment";
    } else {
        std::string_view tag = doc_.tag_name(id);
        if (tag == "a") cls = "HTMLAnchorElement";
        else if (tag == "button") cls = "HTMLButtonElement";
        else if (tag == "input") cls = "HTMLInputElement";
        else if (tag == "form") cls = "HTMLFormElement";
        else if (tag == "div") cls = "HTMLDivElement";
        else if (tag == "body") cls = "HTMLBodyElement";
        else if (tag == "html") cls = "HTMLHtmlElement";
        else if (tag == "script") cls = "HTMLScriptElement";
        else if (tag == "style") cls = "HTMLStyleElement";
        else cls = "HTMLElement";
    }
    Object* o = vm_.new_object(proto);
    o->host_kind = kHostNode;
    o->host_ptr = this;
    o->class_name = std::move(cls);
    set_hid(o, "nid", Value(static_cast<double>(id.index)));
    keep_root(o);
    wrappers_[id.index] = WrapperInfo{id, o};
    return Value(o);
}

dom::NodeId DomBindings::unwrap_node(Value v) const {
    if (!v.is_object()) return dom::kNullNode;
    Object* o = v.as_object();
    if (o->host_kind != kHostNode || o->host_ptr != this) return dom::kNullNode;
    Value nv = get_hid(o, "nid");
    if (!nv.is_number()) return dom::kNullNode;
    uint32_t idx = static_cast<uint32_t>(nv.u.number);
    auto it = wrappers_.find(idx);
    if (it == wrappers_.end() || it->second.obj != o) return dom::kNullNode;
    return doc_.is_valid(it->second.id) ? it->second.id : dom::kNullNode;
}

dom::NodeId DomBindings::owner_node_of(Object* host_obj) const {
    if (!host_obj || host_obj->host_ptr != this) return dom::kNullNode;
    return unwrap_node(get_hid(host_obj, "owner"));
}

Object* DomBindings::wrap_aux(dom::NodeId owner, uint8_t kind, std::string_view cache_key,
                              Object* proto) {
    Value owner_v = wrap_node(owner);
    if (!owner_v.is_object()) return nullptr;
    Object* ow = owner_v.as_object();
    std::string ck = hid(cache_key);
    if (const Property* p = ow->props.find(ck); p && p->value.is_object())
        return p->value.as_object();
    Object* aux = vm_.new_object(proto);
    aux->host_kind = kind;
    aux->host_ptr = this;
    set_hid(aux, "owner", owner_v);
    keep_root(aux);
    ow->props.set(ck, Property{Value(aux), nullptr, nullptr, 0, false});
    return aux;
}

// ---- Host named-property hooks ----

bool DomBindings::host_get(Object* obj, std::string_view key, Value* out) {
    if (!obj || obj->host_ptr != this) return false;
    if (obj->host_kind == kHostNode) {
        if (key.size() > 2 && key.substr(0, 2) == "on") {
            Value v = get_hid(obj, "idl:" + std::string(key));
            *out = v.is_undefined() ? Value(nullptr) : v;
            return true;
        }
        return false;
    }
    dom::NodeId el = owner_node_of(obj);
    if (!el) return false;
    uint32_t idx = 0;
    const bool is_idx = js::parse_array_index(key, idx);

    switch (obj->host_kind) {
        case kHostClassList: {
            auto attr = doc_.get_attribute(el, "class");
            auto tokens = attr ? util::split_ascii_whitespace(*attr) : std::vector<std::string_view>{};
            if (is_idx) {
                if (idx < tokens.size()) {
                    *out = vm_.str(tokens[idx]);
                    return true;
                }
                *out = Value{};
                return true;
            }
            return false;
        }
        case kHostDataset: {
            bool valid = false;
            std::string attr = dataset_key_to_attr(key, &valid);
            if (!valid) return false;
            if (auto v = doc_.get_attribute(el, attr)) {
                *out = vm_.str(*v);
                return true;
            }
            *out = Value{};
            return true;
        }
        case kHostStyleDecl: {
            auto decls = dom_detail::parse_inline_decls(doc_, el);
            if (is_idx) {
                std::unordered_set<std::string> seen;
                size_t ordinal = 0;
                for (const auto& d : decls) {
                    std::string name = dom_detail::decl_name(d);
                    if (!seen.insert(name).second) continue;
                    if (ordinal++ == idx) {
                        *out = vm_.str_owned(std::move(name));
                        return true;
                    }
                }
                *out = Value{};
                return true;
            }
            std::string kebab = util::to_ascii_lower(camel_to_kebab(key));
            if (!dom_detail::is_known_css_property(kebab)) return false;
            *out = vm_.str_owned(dom_detail::inline_get_property(doc_, el, kebab));
            return true;
        }
        case kHostComputedStyle: {
            std::string kebab = util::to_ascii_lower(camel_to_kebab(key));
            if (!dom_detail::is_known_css_property(kebab)) return false;
            *out = vm_.str_owned(dom_detail::computed_css_value(*this, el, kebab));
            return true;
        }
        default:
            return false;
    }
}

bool DomBindings::host_set(Object* obj, const std::string& key, Value val) {
    if (!obj || obj->host_ptr != this) return false;
    if (obj->host_kind == kHostNode) {
        if (key.size() > 2 && key.substr(0, 2) == "on") {
            Value v = (val.is_object() && val.as_object()->callable()) ? val : Value(nullptr);
            set_hid(obj, "idl:" + key, v);
            return true;
        }
        return false;
    }
    dom::NodeId el = owner_node_of(obj);
    if (!el) return false;
    Completion c;

    switch (obj->host_kind) {
        case kHostDataset: {
            bool valid = false;
            std::string attr = dataset_key_to_attr(key, &valid);
            if (!valid) {
                vm_.raise("SyntaxError", "Invalid dataset key '" + key + "'");
                return true;
            }
            std::string s = vm_.to_utf8(val, c);
            if (c.kind == CompletionKind::kThrow) {
                vm_.rethrow(c);
                return true;
            }
            if (auto old = doc_.get_attribute(el, attr); old && *old == s) return true;
            doc_.set_attribute(el, attr, s);
            notify_mutated();
            return true;
        }
        case kHostStyleDecl: {
            std::string kebab = util::to_ascii_lower(camel_to_kebab(key));
            if (!dom_detail::is_known_css_property(kebab)) return false;
            if (val.is_nullish()) {
                dom_detail::inline_remove_property(*this, el, kebab);
                return true;
            }
            std::string s = vm_.to_utf8(val, c);
            if (c.kind == CompletionKind::kThrow) {
                vm_.rethrow(c);
                return true;
            }
            dom_detail::inline_set_property(*this, el, kebab, s, false);
            return true;
        }
        case kHostComputedStyle: {
            std::string kebab = util::to_ascii_lower(camel_to_kebab(key));
            if (dom_detail::is_known_css_property(kebab)) return true;  // read-only: silently ignore
            return false;
        }
        default:
            return false;
    }
}

std::vector<std::string> DomBindings::host_keys(Object* obj, bool enumerable_only) const {
    std::vector<std::string> keys;
    if (!enumerable_only || !obj || obj->host_ptr != this) return keys;
    if (obj->host_kind == kHostNode) return keys;
    dom::NodeId el = owner_node_of(obj);
    if (!el) return keys;
    if (obj->host_kind == kHostDataset) {
        const auto* ed = doc_.as_element(el);
        if (!ed) return keys;
        for (const auto& a : ed->attributes) {
            if (auto k = attr_to_dataset_key(a.name)) keys.push_back(*k);
        }
    } else if (obj->host_kind == kHostClassList) {
        auto attr = doc_.get_attribute(el, "class");
        auto tokens = attr ? util::split_ascii_whitespace(*attr) : std::vector<std::string_view>{};
        for (size_t i = 0; i < tokens.size(); ++i) keys.push_back(std::to_string(i));
    } else if (obj->host_kind == kHostStyleDecl) {
        std::unordered_set<std::string> seen;
        for (const auto& d : dom_detail::parse_inline_decls(doc_, el)) {
            std::string name = dom_detail::decl_name(d);
            if (seen.insert(name).second) {
                keys.push_back(std::to_string(keys.size()));  // dense ordinal below
            }
        }
        keys.clear();
        for (size_t i = 0; i < seen.size(); ++i) keys.push_back(std::to_string(i));
    }
    return keys;
}

// ---- Events ----

Object* DomBindings::make_event(std::string_view type, const DomEventInit& init) {
    js::Vm::DepthGuard dg(vm_);
    Object* ev = vm_.new_object(event_proto_);
    ev->class_name = !init.key.empty() || !init.code.empty() ? "KeyboardEvent"
                     : (init.client_x != 0.0 || init.client_y != 0.0 || type.find("mouse") == 0 ||
                        type == "click" || type == "dblclick")
                         ? "MouseEvent"
                         : "Event";
    ev->host_ptr = this;
    set_hid(ev, "type", vm_.str(type));
    set_hid(ev, "bubbles", Value(init.bubbles));
    set_hid(ev, "cancelable", Value(init.cancelable));
    set_hid(ev, "isTrusted", Value(init.trusted));
    set_hid(ev, "defaultPrevented", Value(false));
    set_hid(ev, "eventPhase", Value(0.0));
    set_hid(ev, "target", Value(nullptr));
    set_hid(ev, "currentTarget", Value(nullptr));
    set_hid(ev, "timeStamp", Value(vm_.now_ms()));
    set_hid(ev, "clientX", Value(init.client_x));
    set_hid(ev, "clientY", Value(init.client_y));
    set_hid(ev, "button", Value(static_cast<double>(init.button)));
    set_hid(ev, "buttons", Value(init.button == 0 ? 1.0 : 0.0));
    set_hid(ev, "detail", Value(static_cast<double>(init.detail)));
    set_hid(ev, "key", vm_.str(init.key));
    set_hid(ev, "code", vm_.str(init.code));
    return ev;
}

bool DomBindings::dispatch_event(dom::NodeId target, std::string_view type, const DomEventInit& init) {
    js::Vm::DepthGuard dg(vm_);
    Object* ev = make_event(type, init);
    return dispatch_event_object(target, ev);
}

bool DomBindings::dispatch_event_object(dom::NodeId target, Object* event) {
    js::Vm::DepthGuard dg(vm_);
    if (!target || !doc_.is_valid(target) || !event) return true;
    if (hid_bool(event, "dispatching")) {
        log_exception("dispatchEvent", vm_.make_error("InvalidStateError", "Event is already being dispatched"));
        return true;
    }
    Value target_v = target == doc_.root() ? Value(document_obj_) : wrap_node(target);
    if (!target_v.is_object()) return true;

    // Build propagation path: [target, parent, ..., document] then window at the end (if bubbles/capture).
    std::vector<Value> node_chain;
    for (dom::NodeId cur = target; cur; cur = doc_.parent(cur)) {
        if (!doc_.is_valid(cur)) break;
        Value w = wrap_node(cur);
        if (w.is_object()) node_chain.push_back(w);
    }
    const bool bubbles = hid_bool(event, "bubbles");
    std::vector<Value> full_path = node_chain;
    full_path.push_back(Value(window_));

    set_hid(event, "target", target_v);
    set_hid(event, "path", Value(vm_.new_array(full_path)));
    set_hid(event, "dispatching", Value(true));
    set_hid(event, "stop", Value(false));
    set_hid(event, "stopNow", Value(false));

    auto invoke_on = [&](Value obj_v, bool is_window, double phase, bool want_capture) {
        if (hid_bool(event, "stop")) return;
        set_hid(event, "currentTarget", obj_v);
        set_hid(event, "eventPhase", Value(phase));
        bool stop_now = false;
        dom::NodeId nid = is_window ? dom::kNullNode : unwrap_node(obj_v);
        invoke_listeners_at(obj_v.as_object(), nid, is_window, event, want_capture, stop_now);
        if (stop_now) set_hid(event, "stop", Value(true));
    };

    // 1) Capturing phase: window -> document -> ... -> target.parent
    for (size_t i = full_path.size(); i-- > 1;) {
        invoke_on(full_path[i], full_path[i].as_object() == window_, 1.0, true);
        if (hid_bool(event, "stop")) break;
    }
    // 2) At-target phase: capture listeners then bubble listeners.
    if (!hid_bool(event, "stop")) {
        invoke_on(target_v, false, 2.0, true);
        if (!hid_bool(event, "stopNow")) {
            set_hid(event, "currentTarget", target_v);
            set_hid(event, "eventPhase", Value(2.0));
            bool stop_now = false;
            invoke_listeners_at(target_v.as_object(), target, false, event, false, stop_now);
            if (stop_now) set_hid(event, "stop", Value(true));
        }
    }
    // 3) Bubbling phase: target.parent -> ... -> document -> window.
    if (bubbles) {
        for (size_t i = 1; i < full_path.size() && !hid_bool(event, "stop"); ++i) {
            invoke_on(full_path[i], full_path[i].as_object() == window_, 3.0, false);
        }
    }

    set_hid(event, "eventPhase", Value(0.0));
    set_hid(event, "currentTarget", Value(nullptr));
    set_hid(event, "dispatching", Value(false));
    vm_.drain_microtasks();

    const bool not_prevented = !hid_bool(event, "defaultPrevented");
    perform_default_action(target, event);
    vm_.drain_microtasks();
    vm_.check_unhandled_rejections();
    return not_prevented;
}

void DomBindings::invoke_listeners_at(Object* target_obj, dom::NodeId node, bool is_window,
                                      Object* event, bool capture_phase, bool& stop_immediate) {
    Value type_v = get_hid(event, "type");
    const std::string type = type_v.is_string() ? type_v.u.string->utf8 : "";
    Value list_v = get_hid(target_obj, "listeners");
    std::vector<Object*> snapshot;
    if (auto* arr = list_v.is_object() ? list_v.as_object()->as_array() : nullptr) {
        for (const Value& item : arr->elems) {
            if (!item.is_object()) continue;
            Object* rec = item.as_object();
            if (hid_bool(rec, "removed")) continue;
            if (hid_bool(rec, "capture") != capture_phase) continue;
            Value rt = get_hid(rec, "type");
            if (rt.is_string() && rt.u.string->utf8 == type) snapshot.push_back(rec);
        }
    }

    auto call_handler = [&](Value fn, Value this_arg) -> Value {
        if (!fn.is_object() || !fn.as_object()->callable()) return {};
        Completion c;
        Value r = vm_.call_from_host(fn, this_arg, {Value(event)}, c);
        if (c.kind == CompletionKind::kThrow) {
            log_exception("Uncaught (in '" + type + "' listener)", c.value);
        }
        // Microtask checkpoint: JS execution context stack is empty after listener returns.
        vm_.drain_microtasks();
        return r;
    };

    for (Object* rec : snapshot) {
        if (hid_bool(rec, "removed")) continue;
        if (hid_bool(rec, "once")) set_hid(rec, "removed", Value(true));
        Value cb = get_hid(rec, "callback");
        Value callable = cb;
        if (cb.is_object() && !cb.as_object()->callable()) {
            Completion c;
            callable = vm_.get_prop(cb, "handleEvent", c);
            if (c.kind == CompletionKind::kThrow) {
                log_exception("handleEvent", c.value);
                continue;
            }
        }
        const bool was_passive = hid_bool(event, "passive");
        set_hid(event, "passive", Value(hid_bool(rec, "passive")));
        call_handler(callable, cb.is_object() && !cb.as_object()->callable() ? cb : Value(target_obj));
        set_hid(event, "passive", Value(was_passive));
        if (hid_bool(event, "stopNow")) {
            stop_immediate = true;
            return;
        }
    }

    if (capture_phase) return;

    // IDL on* property (e.g. el.onclick = fn / window.onload = fn).
    std::string on_key = "on" + type;
    if (const Property* p = target_obj->props.find(hid("idl:" + on_key))) {
        if (p->value.is_object() && p->value.as_object()->callable()) {
            call_handler(p->value, Value(target_obj));
            if (hid_bool(event, "stopNow")) {
                stop_immediate = true;
                return;
            }
        }
    }

    // Content attribute inline handler (onclick="..." on elements; onload on <body> -> window).
    if (!is_window && node && doc_.node(node).is_element()) {
        std::string attr_src;
        bool on_body_window = false;
        if (auto a = doc_.get_attribute(node, on_key)) {
            attr_src = std::string(*a);
            on_body_window = (doc_.tag_name(node) == "body" || doc_.tag_name(node) == "frameset");
        }
        if (!attr_src.empty()) {
            const std::string cache_name = "inline:" + on_key;
            Value fn_v = get_hid(target_obj, cache_name);
            bool need_compile = true;
            if (fn_v.is_object()) {
                Value src = get_hid(fn_v.as_object(), "inlineSource");
                need_compile = !(src.is_string() && src.u.string->utf8 == attr_src);
            }
            if (need_compile) {
                js::EnvObj* scope = vm_.global_env();
                js::EnvObj* doc_env = vm_.new_env(scope);
                doc_env->with_object = document_obj_;
                scope = doc_env;
                if (on_body_window) {
                    js::EnvObj* win_env = vm_.new_env(scope);
                    win_env->with_object = window_;
                    scope = win_env;
                } else {
                    for (dom::NodeId anc = doc_.parent(node); anc; anc = doc_.parent(anc)) {
                        if (doc_.node(anc).is_element() && doc_.tag_name(anc) == "form") {
                            js::EnvObj* fenv = vm_.new_env(scope);
                            fenv->with_object = wrap_node(anc).as_object();
                            scope = fenv;
                            break;
                        }
                    }
                    js::EnvObj* el_env = vm_.new_env(scope);
                    el_env->with_object = target_obj;
                    scope = el_env;
                }
                std::string wrapped = "(function(event){\n" + attr_src + "\n})";
                js::EvalResult er = vm_.eval_expression(wrapped, scope);
                if (er.ok && er.value.is_object()) {
                    set_hid(er.value.as_object(), "inlineSource", vm_.str(attr_src));
                    set_hid(target_obj, cache_name, er.value);
                    fn_v = er.value;
                } else {
                    log_exception("inline " + on_key, er.exception);
                    fn_v = Value{};
                }
            }
            if (fn_v.is_object()) {
                Value this_arg = on_body_window ? Value(window_) : Value(target_obj);
                Value r = call_handler(fn_v, this_arg);
                if (r.is_bool() && !r.u.boolean && hid_bool(event, "cancelable") &&
                    !hid_bool(event, "passive")) {
                    set_hid(event, "defaultPrevented", Value(true));
                }
            }
        }
    }
}

void DomBindings::perform_default_action(dom::NodeId target, Object* event) {
    Value tv = get_hid(event, "type");
    if (!tv.is_string() || hid_bool(event, "defaultPrevented")) return;
    const std::string& type = tv.u.string->utf8;
    if (type == "click") {
        for (dom::NodeId cur = target; cur; cur = doc_.parent(cur)) {
            if (!doc_.is_valid(cur) || !doc_.node(cur).is_element()) continue;
            if (doc_.tag_name(cur) == "a" || doc_.tag_name(cur) == "area") {
                auto href = doc_.get_attribute(cur, "href");
                if (!href) return;
                Value w = wrap_node(cur);
                if (hid_bool(w.as_object(), "clicking")) return;  // re-entrancy guard
                std::string resolved = resolve_url(*href);
                if (opts_.on_navigate) opts_.on_navigate(resolved);
                return;
            }
        }
    } else if (type == "submit") {
        for (dom::NodeId cur = target; cur; cur = doc_.parent(cur)) {
            if (doc_.is_valid(cur) && doc_.node(cur).is_element() && doc_.tag_name(cur) == "form") {
                if (auto action = doc_.get_attribute(cur, "action")) {
                    if (!action->empty() && opts_.on_navigate) opts_.on_navigate(resolve_url(*action));
                }
                return;
            }
        }
    }
}

bool DomBindings::focus_element(dom::NodeId el) {
    js::Vm::DepthGuard dg(vm_);
    if (el && (!doc_.is_valid(el) || !doc_.node(el).is_element())) return false;
    if (el == active_element_) return true;
    dom::NodeId old = active_element_ && doc_.is_valid(active_element_) ? active_element_ : dom::kNullNode;
    active_element_ = el;
    notify_mutated();  // :focus styles may change
    if (old) {
        DomEventInit fi;
        fi.bubbles = false;
        fi.cancelable = false;
        dispatch_event(old, "blur", fi);
        DomEventInit fo = fi;
        fo.bubbles = true;
        dispatch_event(old, "focusout", fo);
    }
    if (el) {
        DomEventInit fi;
        fi.bubbles = false;
        fi.cancelable = false;
        dispatch_event(el, "focus", fi);
        DomEventInit fo = fi;
        fo.bubbles = true;
        dispatch_event(el, "focusin", fo);
    }
    return true;
}

void DomBindings::run_script(std::string_view source, std::string_view filename) {
    js::Vm::DepthGuard dg(vm_);
    js::EvalResult r = vm_.execute(source, std::string(filename));
    if (!r.ok) log_exception(filename, r.exception);
    vm_.drain_microtasks();
}


style::DynamicState DomBindings::current_dynamic_state() const {
    style::DynamicState d = dynamic_state_;
    d.focused = active_element_;
    if (d.hovered && !doc_.is_valid(d.hovered)) d.hovered = dom::kNullNode;
    if (d.active && !doc_.is_valid(d.active)) d.active = dom::kNullNode;
    return d;
}

Object* DomBindings::get_class_list(dom::NodeId el) {
    Object* o = wrap_aux(el, kHostClassList, "classList", token_list_proto_);
    if (o) o->class_name = "DOMTokenList";
    return o;
}

Object* DomBindings::get_inline_style(dom::NodeId el) {
    Object* o = wrap_aux(el, kHostStyleDecl, "style", style_decl_proto_);
    if (o) o->class_name = "CSSStyleDeclaration";
    return o;
}

Object* DomBindings::get_dataset(dom::NodeId el) {
    Object* o = wrap_aux(el, kHostDataset, "dataset", dataset_proto_);
    if (o) o->class_name = "DOMStringMap";
    return o;
}

void DomBindings::dispatch_on_window_only(Object* event) {
    js::Vm::DepthGuard dg(vm_);
    bool stop_now = false;
    invoke_listeners_at(window_, dom::kNullNode, true, event, true, stop_now);
    if (!stop_now) invoke_listeners_at(window_, dom::kNullNode, true, event, false, stop_now);
    set_hid(event, "eventPhase", Value(0.0));
    set_hid(event, "currentTarget", Value(nullptr));
    set_hid(event, "dispatching", Value(false));
    vm_.drain_microtasks();
}

void DomBindings::activate_element(dom::NodeId el, double x, double y, bool trusted) {
    js::Vm::DepthGuard dg(vm_);
    if (!el || !doc_.is_valid(el) || !doc_.node(el).is_element()) return;
    if (doc_.has_attribute(el, "disabled")) return;

    DomEventInit click_init;
    click_init.bubbles = true;
    click_init.cancelable = true;
    click_init.trusted = trusted;
    click_init.client_x = x;
    click_init.client_y = y;

    const std::string_view tag = doc_.tag_name(el);
    auto type_attr = doc_.get_attribute(el, "type");
    const std::string type = type_attr ? util::to_ascii_lower(*type_attr) : "";

    if (tag == "input" && type == "checkbox") {
        const bool was = doc_.has_attribute(el, "checked");
        if (was) doc_.remove_attribute(el, "checked");
        else doc_.set_attribute(el, "checked", "");
        notify_mutated();
        bool proceed = dispatch_event(el, "click", click_init);
        if (!proceed) {
            if (was) doc_.set_attribute(el, "checked", "");
            else doc_.remove_attribute(el, "checked");
            notify_mutated();
            return;
        }
        DomEventInit follow;
        follow.bubbles = true;
        follow.cancelable = false;
        follow.trusted = trusted;
        dispatch_event(el, "input", follow);
        dispatch_event(el, "change", follow);
        return;
    }

    if (tag == "input" && type == "radio") {
        const bool was = doc_.has_attribute(el, "checked");
        auto name_attr = doc_.get_attribute(el, "name");
        std::vector<std::pair<dom::NodeId, bool>> group;
        if (!was) {
            doc_.set_attribute(el, "checked", "");
            if (name_attr && !name_attr->empty()) {
                for (dom::NodeId id : doc_.descendants(doc_.root(), false)) {
                    if (id == el || !doc_.node(id).is_element() || doc_.tag_name(id) != "input")
                        continue;
                    auto t2 = doc_.get_attribute(id, "type");
                    auto n2 = doc_.get_attribute(id, "name");
                    if (t2 && util::ascii_iequals(*t2, "radio") && n2 && *n2 == *name_attr) {
                        bool had = doc_.has_attribute(id, "checked");
                        group.emplace_back(id, had);
                        if (had) doc_.remove_attribute(id, "checked");
                    }
                }
            }
            notify_mutated();
        }
        bool proceed = dispatch_event(el, "click", click_init);
        if (!proceed) {
            if (!was) doc_.remove_attribute(el, "checked");
            for (const auto& [id, had] : group) {
                if (!doc_.is_valid(id)) continue;
                if (had) doc_.set_attribute(id, "checked", "");
                else doc_.remove_attribute(id, "checked");
            }
            notify_mutated();
            return;
        }
        if (!was) {
            DomEventInit follow;
            follow.bubbles = true;
            follow.cancelable = false;
            follow.trusted = trusted;
            dispatch_event(el, "input", follow);
            dispatch_event(el, "change", follow);
        }
        return;
    }

    bool proceed = dispatch_event(el, "click", click_init);
    if (!proceed) return;
    const bool is_submit = (tag == "button" && (type.empty() || type == "submit")) ||
                           (tag == "input" && (type == "submit" || type == "image"));
    if (is_submit) {
        for (dom::NodeId anc = doc_.parent(el); anc; anc = doc_.parent(anc)) {
            if (doc_.node(anc).is_element() && doc_.tag_name(anc) == "form") {
                DomEventInit sub;
                sub.bubbles = true;
                sub.cancelable = true;
                sub.trusted = trusted;
                dispatch_event(anc, "submit", sub);
                break;
            }
        }
    }
}

void DomBindings::log_exception(std::string_view context, Value exc) {
    std::string msg = vm_.format_exception(exc);
    if (vm_.has_exception()) vm_.take_exception();
    std::string line = context.empty() ? msg : std::string(context) + ": " + msg;
    if (vm_.log_sink) vm_.log_sink("error", line);
}

}  // namespace toy::browser

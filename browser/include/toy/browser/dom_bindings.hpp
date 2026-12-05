// Phase 8 — DOM / Event host bindings for the JavaScript VM.
//
// Bridges the generational DOM arena (Phase 1), selector engine (Phase 4) and
// style/layout geometry (Phases 5) into JavaScript:
//   * Identity-preserving node wrappers: document.body === document.body.
//     Wrappers and their listener closures are traced through a single GC root
//     holder owned by DomBindings, so detached nodes with listeners never leak
//     into dangling C++ pointers or get collected while still reachable.
//   * Node / Element / Text / Comment / Document prototypes, classList (DOMTokenList),
//     style (CSSStyleDeclaration camelCase <-> kebab-case), dataset (DOMStringMap),
//     innerHTML/outerHTML fragment parsing, querySelector(All), matches, closest.
//   * DOM Level 2+ event dispatch: window capture -> target -> bubble, listener
//     snapshotting, once/capture/passive flags, stop[Immediate]Propagation,
//     preventDefault, inline on* content attributes compiled with `with (document)
//     with (element)` scope chains, and on* IDL properties.
//   * Microtask checkpoint after every script / listener callback.
//
// Simplifications (see browser/README.md §7):
//   * querySelectorAll / childNodes / children return static JS Arrays (not live NodeLists).
//   * No Shadow DOM, MutationObserver, Range, or DocumentFragment.
//   * <script> elements inserted via innerHTML do not execute (matches HTML Standard).
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "toy/dom/document.hpp"
#include "toy/js/vm.hpp"
#include "toy/layout/layout_tree.hpp"
#include "toy/style/computed.hpp"
#include "toy/style/matcher.hpp"

namespace toy::browser {

enum HostKind : uint8_t {
    kHostNone = 0,
    kHostNode = 1,        // Document / Element / Text / Comment wrapper
    kHostClassList = 2,   // DOMTokenList
    kHostStyleDecl = 3,   // inline CSSStyleDeclaration
    kHostDataset = 4,     // DOMStringMap
    kHostComputedStyle = 5,  // live read-only getComputedStyle view
};

enum class DirtyHint : uint8_t { kNone = 0, kPaint = 1, kStyle = 2, kLayout = 3 };

struct DomEventInit {
    bool bubbles = true;
    bool cancelable = true;
    bool trusted = false;
    double client_x = 0.0;
    double client_y = 0.0;
    int button = 0;
    int detail = 1;
    std::string key;
    std::string code;
};

struct DomBindingsOptions {
    std::string url = "about:blank";
    double viewport_width = 800.0;
    double viewport_height = 600.0;
    // Trusted <a href> / <form action> / location.assign navigation sink.
    std::function<void(const std::string& url)> on_navigate;
    // history.back() / forward() / go(n) sinks (supplied by Tab when available).
    std::function<void(int delta)> on_history_go;
    // history.pushState / replaceState sink (same-document URL update, no reload).
    std::function<void(js::Value state, const std::string& url, bool replace)> on_push_state;
    // Invoked whenever JS mutates DOM structure, attributes, style, or form state.
    std::function<void(DirtyHint hint)> on_mutated;
    // Narrow invalidation signal: ONLY an element's inline `style` attribute changed.
    std::function<void(dom::NodeId el)> on_inline_style_mutated;
    // Geometry & computed-style queries supplied by Tab (flush style/layout first).
    std::function<layout::Rect(dom::NodeId)> border_box_for;
    std::function<const style::ComputedStyle*(dom::NodeId)> computed_style_for;
};

class DomBindings;

namespace dom_detail {
void install_all_prototypes(DomBindings& b);
}

class DomBindings {
public:
    DomBindings(js::Vm& vm, dom::Document& doc, DomBindingsOptions opts = {});
    ~DomBindings();
    DomBindings(const DomBindings&) = delete;
    DomBindings& operator=(const DomBindings&) = delete;

    js::Vm& vm() { return vm_; }
    dom::Document& document() { return doc_; }
    DomBindingsOptions& options() { return opts_; }

    // Identity-preserving wrapper for any live node (undefined for invalid NodeId).
    js::Value wrap_node(dom::NodeId id);
    dom::NodeId unwrap_node(js::Value v) const;  // kNullNode if not a wrapper of this doc

    js::Object* make_event(std::string_view type, const DomEventInit& init = {});
    // Capture -> target -> bubble dispatch + microtask checkpoints + default action.
    // Returns false iff a cancelable event had preventDefault() take effect.
    bool dispatch_event(dom::NodeId target, std::string_view type, const DomEventInit& init = {});
    bool dispatch_event_object(dom::NodeId target, js::Object* event);

    // Executes a <script> block and reports uncaught errors to console.error.
    // Drains microtasks afterwards (HTML "clean up after running script").
    void run_script(std::string_view source, std::string_view filename);

    void set_url(const std::string& url);
    void set_ready_state(std::string_view state);
    std::string title() const;
    void set_title(std::string_view text);
    void notify_mutated(DirtyHint hint = DirtyHint::kStyle);
    void notify_inline_style_mutated(dom::NodeId el);

    js::Object* window_object() const { return window_; }
    js::Object* document_object() const { return document_obj_; }
    js::Object* event_proto() const { return event_proto_; }
    js::Object* binding_handle() const { return binding_handle_; }

    // Internal plumbing shared with dom_prototypes.cpp and native closures.
    void keep_root(js::Object* obj);
    js::Object* make_computed_style(dom::NodeId el);
    void set_history_state(js::Value state, int length);
    js::Value history_state() const;
    style::DynamicState current_dynamic_state() const;
    style::DynamicState& dynamic_state() { return dynamic_state_; }
    void dispatch_on_window_only(js::Object* event);
    js::Object* get_class_list(dom::NodeId el);
    js::Object* get_inline_style(dom::NodeId el);
    js::Object* get_dataset(dom::NodeId el);
    dom::NodeId owner_of(js::Object* host_obj) const { return owner_node_of(host_obj); }
    // Dispatches click with checkbox/radio pre-activation & canceled-activation rollback;
    // triggers form submit for submit buttons when not prevented.
    void activate_element(dom::NodeId el, double x = 0.0, double y = 0.0, bool trusted = false);

    // Focus tracking (shared with :focus pseudo-class state in Tab).
    dom::NodeId active_element() const { return active_element_; }
    bool focus_element(dom::NodeId el);
    std::string resolve_url(std::string_view href) const;

    // Host hooks installed on Vm (also called by Vm::own_keys via host_keys_hook).
    bool host_get(js::Object* obj, std::string_view key, js::Value* out);
    bool host_set(js::Object* obj, const std::string& key, js::Value val);
    std::vector<std::string> host_keys(js::Object* obj, bool enumerable_only) const;

private:
    struct WrapperInfo {
        dom::NodeId id;
        js::Object* obj = nullptr;
    };

    js::Object* make_proto(std::string_view class_name, js::Object* parent);
    void install_prototypes();
    void install_window();
    void update_location_object(const std::string& url);

    js::Object* wrap_aux(dom::NodeId owner, uint8_t kind, std::string_view cache_key,
                         js::Object* proto);
    dom::NodeId owner_node_of(js::Object* host_obj) const;
    void invoke_listeners_at(js::Object* target_obj, dom::NodeId node, bool is_window,
                             js::Object* event, bool capture_phase, bool& stop_immediate);
    void perform_default_action(dom::NodeId target, js::Object* event);
    void log_exception(std::string_view context, js::Value exc);

    js::Vm& vm_;
    dom::Document& doc_;
    DomBindingsOptions opts_;

    js::Object* roots_holder_ = nullptr;  // sole extra GC root; traces all wrappers & protos
    js::Object* binding_handle_ = nullptr;  // host_ptr = this; closure for all native methods
    uint32_t next_root_slot_ = 0;
    std::unordered_map<uint32_t, WrapperInfo> wrappers_;  // by NodeId.index

    js::Object* window_ = nullptr;  // == vm_.global_object()
    js::Object* document_obj_ = nullptr;
    js::Object* event_target_proto_ = nullptr;
    js::Object* node_proto_ = nullptr;
    js::Object* element_proto_ = nullptr;
    js::Object* character_data_proto_ = nullptr;
    js::Object* text_proto_ = nullptr;
    js::Object* comment_proto_ = nullptr;
    js::Object* document_proto_ = nullptr;
    js::Object* event_proto_ = nullptr;
    js::Object* token_list_proto_ = nullptr;
    js::Object* style_decl_proto_ = nullptr;
    js::Object* dataset_proto_ = nullptr;
    js::Object* location_obj_ = nullptr;
    js::Object* history_obj_ = nullptr;

    dom::NodeId active_element_ = dom::kNullNode;
    style::DynamicState dynamic_state_{};
    bool dispatching_ = false;

    friend void dom_detail::install_all_prototypes(DomBindings& b);
};

// CSS property name helpers (shared with tests / getComputedStyle).
std::string camel_to_kebab(std::string_view name);
std::string kebab_to_camel(std::string_view name);
// camelCase data-* conversion per HTML Standard dataset algorithm.
std::string dataset_key_to_attr(std::string_view key, bool* valid = nullptr);
std::optional<std::string> attr_to_dataset_key(std::string_view attr_name);

}  // namespace toy::browser

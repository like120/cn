#include "toy/browser/tab.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>

#include "toy/html/parser.hpp"
#include "toy/util/profile.hpp"
#include "toy/util/string.hpp"

namespace toy::browser {

using js::Property;
using js::Value;

namespace {

bool layout_inputs_equal(const style::StyleTree& old_t, const style::StyleTree& new_t) {
    if (old_t.nodes().size() != new_t.nodes().size()) return false;
    for (size_t i = 0; i < old_t.nodes().size(); ++i) {
        const auto& x = old_t.nodes()[i];
        const auto& y = new_t.nodes()[i];
        if (x.dom_node != y.dom_node || x.is_text != y.is_text ||
            x.subtree_display_none != y.subtree_display_none)
            return false;
        if (x.is_text) {
            // Bare text nodes inherit font-size / line-height / white-space: a dynamic
            // change such as `:hover { font-size: 24px }` MUST trigger relayout.
            if (x.text != y.text || !style::same_text_layout_inputs(x.style, y.style)) return false;
        } else if (!style::same_element_layout_inputs(x.style, y.style)) {
            return false;
        }
    }
    return true;
}

bool is_focusable(const dom::Document& doc, dom::NodeId el) {
    if (!el || !doc.node(el).is_element() || doc.has_attribute(el, "disabled")) return false;
    std::string_view tag = doc.tag_name(el);
    if (tag == "button" || tag == "input" || tag == "select" || tag == "textarea") return true;
    if ((tag == "a" || tag == "area") && doc.has_attribute(el, "href")) return true;
    if (doc.has_attribute(el, "contenteditable")) return true;
    if (auto ti = doc.get_attribute(el, "tabindex")) {
        if (!ti->empty() && (*ti)[0] != '-') return true;
    }
    return false;
}

std::string strip_fragment(std::string_view u) {
    auto pos = u.find('#');
    return std::string(pos == std::string_view::npos ? u : u.substr(0, pos));
}

std::optional<std::string> decode_data_html(std::string_view url) {
    if (url.size() < 5 || util::to_ascii_lower(url.substr(0, 5)) != "data:") return std::nullopt;
    auto comma = url.find(',');
    if (comma == std::string_view::npos) return std::string();
    std::string_view header = url.substr(5, comma - 5);
    std::string_view payload = url.substr(comma + 1);
    std::string lowered = util::to_ascii_lower(header);
    if (!lowered.empty() && lowered.rfind("text/html", 0) != 0 &&
        lowered.rfind("text/plain", 0) != 0 && lowered != ";base64")
        return std::string();
    bool b64 = lowered.size() >= 7 && lowered.substr(lowered.size() - 7) == ";base64";
    if (!b64) return net::percent_decode(payload);
    auto b64val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::string out;
    uint32_t acc = 0;
    int bits = 0;
    for (char c : payload) {
        int v = b64val(c);
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 0xFF));
        }
    }
    return out;
}

}  // namespace

Tab::Tab(TabOptions opts) : opts_(std::move(opts)), fonts_(opts_.shared_fonts) {
    if (!fonts_) fonts_ = std::make_shared<paint::FontManager>();
    if (opts_.viewport_width < 1) opts_.viewport_width = 1;
    if (opts_.viewport_height < 1) opts_.viewport_height = 1;
    if (opts_.max_history < 1) opts_.max_history = 1;
}

Tab::~Tab() {
    // Destroy bindings before their VMs (Page member order already enforces this).
    history_.clear();
}

void Tab::attach_page_callbacks(Page& page) {
    DomBindingsOptions bopts;
    bopts.url = page.url;
    bopts.viewport_width = opts_.viewport_width;
    bopts.viewport_height = opts_.viewport_height;
    bopts.on_mutated = [this](DirtyHint hint) {
        if (!history_.empty()) {
            history_[index_]->last_notified_epoch = history_[index_]->doc.mutation_epoch();
        }
        mark_dirty(hint);
    };
    bopts.on_inline_style_mutated = [this](dom::NodeId el) { mark_inline_style_dirty(el); };
    bopts.on_navigate = [this](const std::string& u) { request_navigate(u); };
    bopts.on_history_go = [this](int delta) { request_history_go(delta); };
    bopts.on_push_state = [this](Value state, const std::string& u, bool replace) {
        handle_push_state(state, u, replace);
    };
    bopts.border_box_for = [this](dom::NodeId el) { return border_box_for(el); };
    bopts.computed_style_for = [this](dom::NodeId el) { return computed_style_for(el); };
    page.bindings = std::make_unique<DomBindings>(*page.vm, page.doc, std::move(bopts));
    page.bindings->set_history_state(page.history_state, static_cast<int>(history_.size()));
    page.vm->log_sink = [this](std::string_view level, std::string_view line) {
        std::string entry = "[" + std::string(level) + "] " + std::string(line);
        console_log_.push_back(entry);
        if (level == "error") page_errors_.push_back(std::string(line));
    };
}

bool Tab::install_loaded_page(net::LoadedPage&& loaded, const std::string& requested_url) {
    if (!loaded.ok) {
        page_errors_.push_back("navigation failed: " + loaded.error);
        return false;
    }
    if (replace_on_install_ && !history_.empty()) {
        replace_on_install_ = false;
        history_.erase(history_.begin() + static_cast<std::ptrdiff_t>(index_));
    } else if (!history_.empty() && index_ + 1 < history_.size()) {
        history_.resize(index_ + 1);
    }
    auto page = std::make_unique<Page>();
    page->url = loaded.url.valid() ? loaded.url.serialize() : requested_url;
    if (auto hash_pos = requested_url.find('#');
        hash_pos != std::string::npos && loaded.url.valid()) {
        page->url = loaded.url.without_fragment() + requested_url.substr(hash_pos);
    }
    page->base_url = loaded.base_url.valid() ? loaded.base_url.serialize() : page->url;
    page->doc = std::move(loaded.document);
    page->external_sheets = std::move(loaded.external_sheets);
    page->inline_style_sheets = std::move(loaded.inline_style_sheets);
    page->load_log = std::move(loaded.log);
    page->vm = std::make_unique<js::Vm>(opts_.vm_limits);
    Page* raw = page.get();
    history_.push_back(std::move(page));
    if (history_.size() > opts_.max_history) {
        history_.erase(history_.begin());
    }
    index_ = history_.size() - 1;

    attach_page_callbacks(*raw);
    if (opts_.execute_scripts) {
        run_page_scripts(*raw);
        if (index_ >= history_.size() || history_[index_].get() != raw) return true;  // superseded
        finish_load(*raw);
    } else {
        raw->bindings->set_ready_state("complete");
    }
    ensure_layout();
    if (auto hp = raw->url.find('#'); hp != std::string::npos) {
        apply_fragment(*raw, std::string_view(raw->url).substr(hp + 1));
    }
    return true;
}

bool Tab::navigate(std::string_view url_str) {
    if (callback_depth_ > 0) {
        request_navigate(std::string(url_str));
        return true;
    }
    CallbackScope scope(*this);
    std::string resolved(url_str);
    if (!history_.empty()) {
        Page& cur = *history_[index_];
        if (auto base = net::parse_url(cur.base_url.empty() ? cur.url : cur.base_url)) {
            if (auto r = net::resolve_url(*base, url_str)) resolved = r->serialize();
        }
    }

    // Same-document fragment navigation: no reload, preserve JS realm, update URL + scroll.
    if (!history_.empty()) {
        Page& cur = *history_[index_];
        auto hp = resolved.find('#');
        if (hp != std::string::npos &&
            strip_fragment(resolved) == strip_fragment(cur.url) && !strip_fragment(resolved).empty()) {
            std::string old_url = cur.url;
            cur.url = resolved;
            cur.bindings->set_url(resolved);
            ensure_layout();
            apply_fragment(cur, std::string_view(resolved).substr(hp + 1));
            auto* ev = cur.bindings->make_event("hashchange");
            ev->props.set("oldURL", Property{cur.vm->str(old_url)});
            ev->props.set("newURL", Property{cur.vm->str(resolved)});
            cur.bindings->dispatch_on_window_only(ev);
            return true;
        }
    }

    if (resolved == "about:blank") {
        return load_html("<!doctype html><html><head></head><body></body></html>", "about:blank");
    }
    if (auto data_html = decode_data_html(resolved)) {
        net::DocumentLoader loader(net::ResourceLoader(opts_.load_options), opts_.page_options);
        net::LoadedPage lp;
        net::Url synthetic;
        if (!history_.empty()) {
            if (auto b = net::parse_url(history_[index_]->base_url)) synthetic = *b;
        }
        loader.populate_from_html(*data_html, synthetic, lp);
        lp.url = net::Url{};  // keep data: URL verbatim
        return install_loaded_page(std::move(lp), resolved);
    }

    auto parsed = net::parse_url(resolved);
    if (!parsed || !parsed->valid()) {
        page_errors_.push_back("invalid or unsupported URL: " + resolved);
        return false;
    }
    net::DocumentLoader loader(net::ResourceLoader(opts_.load_options), opts_.page_options);
    net::LoadedPage lp = loader.load(*parsed);
    if (!lp.ok) {
        page_errors_.push_back("navigation failed: " + (lp.error.empty() ? resolved : lp.error));
        return false;
    }
    return install_loaded_page(std::move(lp), resolved);
}

bool Tab::load_html(std::string_view html, std::string_view url_str) {
    CallbackScope scope(*this);
    net::Url doc_url;
    if (url_str != "about:blank") {
        if (auto u = net::parse_url(url_str)) doc_url = *u;
        else if (!history_.empty()) {
            if (auto base = net::parse_url(history_[index_]->base_url)) {
                if (auto r = net::resolve_url(*base, url_str)) doc_url = *r;
            }
        }
    }
    net::DocumentLoader loader(net::ResourceLoader(opts_.load_options), opts_.page_options);
    net::LoadedPage lp;
    loader.populate_from_html(html, doc_url, lp);
    if (url_str == "about:blank") lp.url = net::Url{};
    return install_loaded_page(std::move(lp), std::string(url_str));
}

void Tab::run_page_scripts(Page& page) {
    profile::ScopedTimer timer(&profile::PipelineProfile::js_exec_ms);
    net::ResourceLoader resources(opts_.load_options);
    auto base_url = net::parse_url(page.base_url);
    std::vector<dom::NodeId> scripts;
    for (dom::NodeId id : page.doc.descendants(page.doc.root(), true)) {
        if (page.doc.node(id).is_element() && page.doc.tag_name(id) == "script") scripts.push_back(id);
    }
    size_t inline_idx = 0;
    for (dom::NodeId id : scripts) {
        if (!page.doc.is_valid(id) || !page.doc.parent(id)) continue;  // removed by earlier script
        if (auto t = page.doc.get_attribute(id, "type")) {
            std::string type = util::to_ascii_lower(util::trim_ascii_whitespace(*t));
            if (!type.empty() && type != "text/javascript" && type != "application/javascript" &&
                type != "text/ecmascript" && type != "application/ecmascript" && type != "module")
                continue;
        }
        if (auto src = page.doc.get_attribute(id, "src"); src && !src->empty()) {
            auto target = base_url ? net::resolve_url(*base_url, *src) : net::parse_url(*src);
            if (!target) {
                page_errors_.push_back("script: invalid src \"" + std::string(*src) + "\"");
                continue;
            }
            net::FetchResult res = resources.fetch(*target);
            page.load_log.push_back("js: <script src> " + target->without_fragment() + " -> " +
                                    (res.ok ? "200" : "ERR"));
            if (!res.ok) {
                DomEventInit ei;
                ei.bubbles = false;
                ei.cancelable = false;
                page.bindings->dispatch_event(id, "error", ei);
                continue;
            }
            ++stats_.scripts_executed;
            page.bindings->run_script(res.body_text(), res.final_url.serialize());
        } else {
            ++stats_.scripts_executed;
            std::string name = page.url + "#inline-" + std::to_string(++inline_idx);
            page.bindings->run_script(page.doc.text_content(id), name);
        }
    }
    for (const auto& rej : page.vm->unhandled_rejections) page_errors_.push_back(rej);
}

void Tab::finish_load(Page& page) {
    profile::ScopedTimer timer(&profile::PipelineProfile::js_exec_ms);
    page.vm->drain_microtasks();
    page.bindings->set_ready_state("interactive");
    DomEventInit dcl;
    dcl.bubbles = true;
    dcl.cancelable = false;
    page.bindings->dispatch_event(page.doc.root(), "DOMContentLoaded", dcl);

    page.bindings->set_ready_state("complete");
    DomEventInit li;
    li.bubbles = false;
    li.cancelable = false;
    li.trusted = true;
    for (dom::NodeId id : page.doc.descendants(page.doc.root(), false)) {
        if (page.doc.node(id).is_element() && page.doc.tag_name(id) == "body") {
            page.bindings->dispatch_event(id, "load", li);
            break;
        }
    }
    auto* win_ev = page.bindings->make_event("load", li);
    page.bindings->dispatch_on_window_only(win_ev);
    page.vm->drain_microtasks();
    page.vm->check_unhandled_rejections();
    for (const auto& rej : page.vm->unhandled_rejections) {
        if (std::find(page_errors_.begin(), page_errors_.end(), rej) == page_errors_.end())
            page_errors_.push_back(rej);
    }
}

void Tab::apply_fragment(Page& page, std::string_view fragment) {
    if (fragment.empty()) {
        page.scroll_y = 0.0;
        return;
    }
    std::string want = net::percent_decode(fragment);
    for (dom::NodeId id : page.doc.descendants(page.doc.root(), false)) {
        if (!page.doc.node(id).is_element()) continue;
        bool match = page.doc.element_id(id) == want;
        if (!match && page.doc.tag_name(id) == "a") {
            if (auto n = page.doc.get_attribute(id, "name")) match = (*n == want);
        }
        if (match) {
            layout::Rect r = border_box_for(id);
            scroll_to(r.y + page.scroll_y);
            return;
        }
    }
}

namespace {

bool is_in_document(const dom::Document& doc, dom::NodeId id) {
    if (!id || !doc.is_valid(id)) return false;
    for (dom::NodeId cur = id; cur; cur = doc.parent(cur)) {
        if (cur == doc.root()) return true;
    }
    return false;
}

dom::NodeId dom_lca(const dom::Document& doc, dom::NodeId a, dom::NodeId b) {
    if (!is_in_document(doc, a) || !is_in_document(doc, b)) return dom::kNullNode;
    size_t da = 0, db = 0;
    for (dom::NodeId p = a; p; p = doc.parent(p)) ++da;
    for (dom::NodeId p = b; p; p = doc.parent(p)) ++db;
    while (da > db) { a = doc.parent(a); --da; }
    while (db > da) { b = doc.parent(b); --db; }
    while (a != b) { a = doc.parent(a); b = doc.parent(b); }
    return a;
}

}  // namespace

void Tab::mark_dirty(DirtyHint hint) {
    ++stats_.mutations;
    if (history_.empty()) return;
    Page& p = *history_[index_];
    if (hint >= DirtyHint::kStyle) {
        p.inline_style_only = false;
        p.inline_style_lca = dom::kNullNode;
    }
    if (hint >= DirtyHint::kLayout) p.author_styles.reset();
    if (static_cast<uint8_t>(hint) > static_cast<uint8_t>(p.dirty)) p.dirty = hint;
}

void Tab::mark_inline_style_dirty(dom::NodeId el) {
    ++stats_.mutations;
    if (history_.empty()) return;
    Page& p = *history_[index_];
    p.last_notified_epoch = p.doc.mutation_epoch();
    if (p.dirty >= DirtyHint::kLayout || !p.style_tree || !is_in_document(p.doc, el) ||
        !p.doc.as_element(el)) {
        p.inline_style_only = false;
        p.inline_style_lca = dom::kNullNode;
    } else if (p.dirty < DirtyHint::kStyle) {
        p.inline_style_only = true;
        p.inline_style_lca = el;
    } else if (p.inline_style_only) {
        p.inline_style_lca = dom_lca(p.doc, p.inline_style_lca, el);
        if (!p.inline_style_lca) p.inline_style_only = false;
    }
    if (static_cast<uint8_t>(DirtyHint::kStyle) > static_cast<uint8_t>(p.dirty)) {
        p.dirty = DirtyHint::kStyle;
    }
}

void Tab::request_navigate(const std::string& url) {
    if (url.empty()) return;
    pending_nav_ = PendingNav{NavKind::kNavigate, url, 0};
    if (callback_depth_ == 0) flush_pending_navigation();
}

void Tab::request_history_go(int delta) {
    if (delta == 0) return;
    pending_nav_ = PendingNav{NavKind::kGo, "", delta};
    if (callback_depth_ == 0) flush_pending_navigation();
}

void Tab::handle_push_state(Value state, const std::string& url, bool replace) {
    if (history_.empty()) return;
    Page& p = *history_[index_];
    p.history_state = state;
    p.url = url;
    p.bindings->set_history_state(state, static_cast<int>(history_.size()));
    if (auto hp = url.find('#'); hp != std::string::npos) {
        apply_fragment(p, std::string_view(url).substr(hp + 1));
    }
    (void)replace;  // Session history entries own isolated JS realms; see README §7.
}

void Tab::flush_pending_navigation() {
    if (flushing_nav_) return;
    flushing_nav_ = true;
    for (int budget = 0; budget < 16 && pending_nav_; ++budget) {
        PendingNav req = *pending_nav_;
        pending_nav_.reset();
        switch (req.kind) {
            case NavKind::kNavigate: navigate(req.url); break;
            case NavKind::kGo: go(req.delta); break;
            case NavKind::kReload: reload(); break;
            case NavKind::kScrollFragment: break;
        }
    }
    if (pending_nav_) {
        page_errors_.push_back("navigation aborted: script-initiated navigation loop (>16)");
        pending_nav_.reset();
    }
    flushing_nav_ = false;
}

bool Tab::go(int delta) {
    if (callback_depth_ > 0) {
        request_history_go(delta);
        return true;
    }
    CallbackScope scope(*this);
    if (history_.empty() || delta == 0) return false;
    const int64_t target = static_cast<int64_t>(index_) + delta;
    if (target < 0 || target >= static_cast<int64_t>(history_.size())) return false;
    index_ = static_cast<size_t>(target);
    Page& p = *history_[index_];
    p.bindings->set_history_state(p.history_state, static_cast<int>(history_.size()));
    ensure_layout();
    auto* ev = p.bindings->make_event("popstate");
    ev->props.set("state", Property{p.history_state});
    p.bindings->dispatch_on_window_only(ev);
    p.vm->drain_microtasks();
    return true;
}

bool Tab::reload() {
    if (history_.empty()) return false;
    if (callback_depth_ > 0) {
        pending_nav_ = PendingNav{NavKind::kReload, "", 0};
        return true;
    }
    CallbackScope scope(*this);
    std::string u = history_[index_]->url;
    replace_on_install_ = true;
    pending_nav_ = PendingNav{NavKind::kNavigate, u, 0};
    return true;
}

const std::string& Tab::url() const {
    static const std::string kBlank = "about:blank";
    return history_.empty() ? kBlank : history_[index_]->url;
}

std::string Tab::title() const {
    if (history_.empty()) return {};
    const Page& p = *history_[index_];
    for (dom::NodeId id : p.doc.descendants(p.doc.root(), false)) {
        if (p.doc.node(id).is_element() && p.doc.tag_name(id) == "title")
            return p.doc.text_content(id);
    }
    return {};
}

// ---- Pipeline ----

void Tab::ensure_style() { ensure_layout(); }

void Tab::ensure_layout() {
    if (history_.empty()) return;
    Page& p = *history_[index_];
    // Catch direct C++ DOM mutations that bypassed DomBindings callbacks (even if JS
    // subsequently raised kStyle via hover or inline style writes).
    if (p.doc.mutation_epoch() != p.last_notified_epoch) {
        p.dirty = DirtyHint::kLayout;
        p.inline_style_only = false;
        p.inline_style_lca = dom::kNullNode;
        p.author_styles.reset();
    }
    if (p.dirty >= DirtyHint::kStyle || !p.style_tree) {
        style::StyleContext ctx;
        ctx.viewport_width = opts_.viewport_width;
        ctx.viewport_height = opts_.viewport_height;
        ctx.dynamic_state = p.bindings->current_dynamic_state();
        if (!p.author_styles || p.author_styles->viewport_width != ctx.viewport_width ||
            p.author_styles->viewport_height != ctx.viewport_height) {
            p.author_styles = style::assemble_author_styles(p.doc, p.external_sheets, ctx,
                                                            &p.inline_style_sheets);
        }
        bool handled_incrementally = false;
        if (p.dirty == DirtyHint::kStyle && p.style_tree && p.layout_tree &&
            p.inline_style_only && p.inline_style_lca) {
            bool geom_changed = false;
            if (style::restyle_subtree_in_place(*p.style_tree, p.inline_style_lca,
                                                *p.author_styles, ctx, &geom_changed)) {
                ++stats_.style_builds;
                ++stats_.incremental_restyles;
                handled_incrementally = true;
                if (!geom_changed) {
                    ++stats_.skipped_layouts;
                    p.dirty = DirtyHint::kPaint;
                } else {
                    p.dirty = DirtyHint::kLayout;
                }
            }
        }
        if (!handled_incrementally) {
            style::StyleTree next =
                style::build_style_tree_with_rules(p.doc, *p.author_styles, ctx);
            ++stats_.style_builds;
            if (p.dirty == DirtyHint::kStyle && p.style_tree && p.layout_tree &&
                layout_inputs_equal(*p.style_tree, next)) {
                // Move-assign into the engaged optional: &*p.style_tree is unchanged, so the
                // cached LayoutTree's styles_ pointer remains valid and layout is skipped.
                ++stats_.skipped_layouts;
                *p.style_tree = std::move(next);
                p.dirty = DirtyHint::kPaint;
            } else {
                if (p.style_tree) *p.style_tree = std::move(next);
                else p.style_tree.emplace(std::move(next));
                p.dirty = DirtyHint::kLayout;
            }
        }
        p.inline_style_only = false;
        p.inline_style_lca = dom::kNullNode;
        // StyleTree is now in sync with every DOM attribute/text/structure input; clear
        // per-node dirty flags even when layout is skipped so a later kPaint (scroll)
        // is not spuriously escalated back to kLayout.
        for (dom::NodeId id : p.doc.descendants(p.doc.root(), true))
            p.doc.node(id).dirty = dom::DirtyFlags::kNone;
        p.last_notified_epoch = p.doc.mutation_epoch();
    }
    if (p.dirty >= DirtyHint::kLayout || !p.layout_tree) {
        paint::TrueTypeTextMeasurer measurer(fonts_);
        layout::LayoutOptions lopts;
        lopts.viewport_width = opts_.viewport_width;
        lopts.viewport_height = opts_.viewport_height;
        {
            profile::ScopedTimer timer(&profile::PipelineProfile::layout_ms);
            if (p.layout_tree) {
                layout::build_and_layout_into(*p.style_tree, measurer, *p.layout_tree, lopts);
            } else {
                p.layout_tree.emplace(layout::build_and_layout(*p.style_tree, measurer, lopts));
            }
        }
        ++stats_.layout_builds;
        p.dirty = DirtyHint::kPaint;
        p.scroll_y = std::clamp(p.scroll_y, 0.0, max_scroll_y(p));
    }
}

paint::Bitmap Tab::render(bool full_page) { return render_ref(full_page); }

const paint::Bitmap& Tab::render_ref(bool full_page) {
    ensure_layout();
    if (history_.empty() || !history_[index_]->layout_tree) {
        thread_local paint::Bitmap empty;
        if (empty.width() != opts_.viewport_width || empty.height() != opts_.viewport_height) {
            empty.reset(opts_.viewport_width, opts_.viewport_height, css::Color{255, 255, 255, 255});
        }
        return empty;
    }
    Page& p = *history_[index_];
    const int full_h =
        std::max(opts_.viewport_height, static_cast<int>(std::ceil(p.layout_tree->document_height())));
    const int out_h = full_page ? full_h : opts_.viewport_height;
    if (!p.display_list || p.dl_width != opts_.viewport_width || p.dl_height != full_h ||
        p.dirty >= DirtyHint::kPaint) {
        profile::ScopedTimer timer(&profile::PipelineProfile::display_list_ms);
        if (!p.display_list) p.display_list.emplace();
        paint::build_display_list_into(*p.layout_tree, opts_.viewport_width, full_h,
                                       *p.display_list);
        p.dl_width = opts_.viewport_width;
        p.dl_height = full_h;
        p.dirty = DirtyHint::kNone;
        ++p.dl_generation;
        ++stats_.display_list_builds;
    }
    const double effective_scroll = full_page ? 0.0 : p.scroll_y;
    {
        profile::ScopedTimer timer(&profile::PipelineProfile::rasterize_ms);
        const bool size_changed =
            p.frame_w != opts_.viewport_width || p.frame_h != out_h || p.frame_full_page != full_page;
        if (!size_changed && p.frame_valid && p.painted_dl_generation == p.dl_generation &&
            p.frame_scroll_y == effective_scroll) {
            ++stats_.cached_frame_hits;
            return p.frame;
        }
        paint::RenderView view;
        view.offset_y = full_page ? 0.0 : -p.scroll_y;
        bool painted_partial = false;
        if (!size_changed && p.frame_valid && p.frame_scroll_y == effective_scroll &&
            !p.painted_meta.empty() && p.painted_dl_generation != p.dl_generation) {
            profile::ScopedTimer diff_timer(&profile::PipelineProfile::damage_diff_ms);
            const paint::DamageRect dmg = paint::compute_meta_damage(
                p.painted_meta, *p.display_list, *fonts_, opts_.viewport_width, out_h,
                view.offset_y);
            if (dmg.empty()) {
                p.painted_dl_generation = p.dl_generation;
                ++stats_.cached_frame_hits;
                return p.frame;
            }
            if (!dmg.full) {
                p.frame.clear_rect(dmg.x0, dmg.y0, dmg.x1, dmg.y1, p.display_list->canvas_color);
                view.clip_to_rect = true;
                view.clip_x0 = dmg.x0;
                view.clip_y0 = dmg.y0;
                view.clip_x1 = dmg.x1;
                view.clip_y1 = dmg.y1;
                painted_partial = true;
            }
        }
        if (!painted_partial) {
            p.frame.reset(opts_.viewport_width, out_h, p.display_list->canvas_color);
        }
        paint::render_display_list(*p.display_list, p.frame, *fonts_, &glyph_cache_, view);
        // Ping-pong shadow buffers: copy into the spare (which already owns capacity from
        // two frames ago) then swap — zero heap allocations/page faults per painted frame.
        p.spare_meta = p.display_list->meta;
        p.painted_meta.swap(p.spare_meta);
        if (painted_partial) ++stats_.dirty_rect_rasters;
        p.frame_w = opts_.viewport_width;
        p.frame_h = out_h;
        p.frame_full_page = full_page;
        p.frame_valid = true;
        p.frame_scroll_y = effective_scroll;
        p.painted_dl_generation = p.dl_generation;
        ++stats_.rasterizations;
        return p.frame;
    }
}

std::string Tab::save_png(const std::string& path, bool full_page) {
    const paint::Bitmap& bmp = render_ref(full_page);
    thread_local std::vector<uint8_t> straight;
    bmp.to_straight_rgba(straight);
    const auto png = paint::encode_png_rgba8(bmp.width(), bmp.height(), straight);
    std::error_code ec;
    const std::filesystem::path fp(path);
    if (fp.has_parent_path()) std::filesystem::create_directories(fp.parent_path(), ec);
    std::string err;
    if (!paint::write_file_bytes(path, png, &err)) return err;
    return {};
}

layout::Rect Tab::border_box_for(dom::NodeId el) {
    ensure_layout();
    if (history_.empty() || !el || !history_[index_]->layout_tree) return {};
    Page& p = *history_[index_];
    if (!p.doc.is_valid(el)) return {};
    bool found = false;
    layout::Rect acc{};
    for (const auto& box : p.layout_tree->boxes()) {
        if (box.dom_node != el) continue;
        if (box.type != layout::BoxType::kBlock && box.type != layout::BoxType::kInline &&
            box.type != layout::BoxType::kInlineBlock)
            continue;
        // Construction-tree inline placeholders (0x0, parented under blocks) are not laid-out
        // fragments; real inline fragments are always direct children of a kLineBox.
        if (box.type == layout::BoxType::kInline &&
            (!box.parent ||
             p.layout_tree->boxes()[box.parent].type != layout::BoxType::kLineBox))
            continue;
        layout::Rect r = paint::visual_border_box(box);
        if (r.width <= 0.0 && r.height <= 0.0) continue;
        if (!found) {
            acc = r;
            found = true;
        } else {
            double x0 = std::min(acc.x, r.x);
            double y0 = std::min(acc.y, r.y);
            double x1 = std::max(acc.right(), r.right());
            double y1 = std::max(acc.bottom(), r.bottom());
            acc = layout::Rect{x0, y0, x1 - x0, y1 - y0};
        }
    }
    if (!found) return {};
    acc.y -= p.scroll_y;
    return acc;
}

const style::ComputedStyle* Tab::computed_style_for(dom::NodeId el) {
    ensure_layout();
    if (history_.empty() || !el) return nullptr;
    Page& p = *history_[index_];
    if (!p.style_tree || !p.doc.is_valid(el)) return nullptr;
    style::StyleNodeId sid = p.style_tree->style_node_for(el);
    if (!sid) return nullptr;
    return &(*p.style_tree)[sid].style;
}

double Tab::max_scroll_y(Page& page) {
    if (!page.layout_tree) return 0.0;
    return std::max(0.0, page.layout_tree->document_height() - opts_.viewport_height);
}

// ---- Input ----

bool Tab::scroll_to(double y) {
    if (history_.empty()) return false;
    ensure_layout();
    Page& p = *history_[index_];
    double clamped = std::clamp(y, 0.0, max_scroll_y(p));
    if (clamped == p.scroll_y) return false;
    p.scroll_y = clamped;
    return true;
}

double Tab::scroll_y() const {
    return history_.empty() ? 0.0 : history_[index_]->scroll_y;
}

bool Tab::click(double x, double y) {
    CallbackScope scope(*this);
    ensure_layout();
    if (history_.empty()) return false;
    Page& p = *history_[index_];
    Page* raw = &p;
    layout::LayoutBoxId bid = p.layout_tree->hit_test(x, y + p.scroll_y);
    if (!bid) return false;
    dom::NodeId node = dom::kNullNode;
    for (layout::LayoutBoxId cur = bid; cur; cur = p.layout_tree->boxes()[cur].parent) {
        if (p.layout_tree->boxes()[cur].dom_node) {
            node = p.layout_tree->boxes()[cur].dom_node;
            break;
        }
    }
    if (!node || !p.doc.is_valid(node)) return false;
    while (node && !p.doc.node(node).is_element()) node = p.doc.parent(node);
    if (!node) return false;

    auto& dyn = p.bindings->dynamic_state();
    if (dyn.active != node) {
        dyn.active = node;
        mark_dirty(DirtyHint::kStyle);
    }
    DomEventInit mi;
    mi.bubbles = true;
    mi.cancelable = true;
    mi.trusted = true;
    mi.client_x = x;
    mi.client_y = y;
    bool md_ok = p.bindings->dispatch_event(node, "mousedown", mi);
    if (index_ >= history_.size() || history_[index_].get() != raw) return true;

    if (md_ok) {
        dom::NodeId focus_target = dom::kNullNode;
        for (dom::NodeId cur = node; cur; cur = p.doc.parent(cur)) {
            if (is_focusable(p.doc, cur)) { focus_target = cur; break; }
        }
        p.bindings->focus_element(focus_target);
        if (index_ >= history_.size() || history_[index_].get() != raw) return true;
    }
    p.bindings->dispatch_event(node, "mouseup", mi);
    if (index_ >= history_.size() || history_[index_].get() != raw) return true;

    if (dyn.active) {
        dyn.active = dom::kNullNode;
        mark_dirty(DirtyHint::kStyle);
    }
    p.bindings->activate_element(node, x, y, /*trusted=*/true);
    return true;
}

bool Tab::click_element(dom::NodeId el) {
    if (history_.empty() || !el) return false;
    ensure_layout();
    layout::Rect r = border_box_for(el);
    if (r.width <= 0.0 && r.height <= 0.0) return false;
    // Scroll into view if outside viewport vertically.
    Page& p = *history_[index_];
    if (r.y < 0.0) scroll_to(p.scroll_y + r.y - 8.0);
    else if (r.bottom() > opts_.viewport_height)
        scroll_to(p.scroll_y + r.bottom() - opts_.viewport_height + 8.0);
    r = border_box_for(el);
    const double vis_top = std::max(0.0, r.y);
    const double vis_bot = std::min(static_cast<double>(opts_.viewport_height), r.bottom());
    const double vis_left = std::max(0.0, r.x);
    const double vis_right = std::min(static_cast<double>(opts_.viewport_width), r.right());
    if (vis_bot <= vis_top || vis_right <= vis_left) return false;
    double cx = (vis_left + vis_right) / 2.0;
    double cy = (vis_top + vis_bot) / 2.0;
    return click(cx, cy);
}

bool Tab::click_selector(std::string_view selector) {
    if (history_.empty()) return false;
    Page& p = *history_[index_];
    bool valid = false;
    dom::NodeId el = style::query_selector(p.doc, p.doc.root(), selector, &valid,
                                           p.bindings->current_dynamic_state());
    if (!valid || !el) return false;
    return click_element(el);
}

bool Tab::mouse_move(double x, double y) {
    CallbackScope scope(*this);
    ensure_layout();
    if (history_.empty()) return false;
    Page& p = *history_[index_];
    layout::LayoutBoxId bid = p.layout_tree->hit_test(x, y + p.scroll_y);
    dom::NodeId node = dom::kNullNode;
    for (layout::LayoutBoxId cur = bid; cur; cur = p.layout_tree->boxes()[cur].parent) {
        if (p.layout_tree->boxes()[cur].dom_node) {
            node = p.layout_tree->boxes()[cur].dom_node;
            break;
        }
    }
    while (node && !p.doc.node(node).is_element()) node = p.doc.parent(node);
    auto& dyn = p.bindings->dynamic_state();
    if (dyn.hovered == node) return false;
    dom::NodeId old = dyn.hovered;
    dyn.hovered = node;
    mark_dirty(DirtyHint::kStyle);
    DomEventInit mi;
    mi.bubbles = false;
    mi.cancelable = false;
    mi.trusted = true;
    mi.client_x = x;
    mi.client_y = y;
    if (old && p.doc.is_valid(old)) p.bindings->dispatch_event(old, "mouseout", mi);
    if (node) {
        p.bindings->dispatch_event(node, "mouseover", mi);
        DomEventInit mm = mi;
        mm.bubbles = true;
        p.bindings->dispatch_event(node, "mousemove", mm);
    }
    return true;
}

bool Tab::set_input_value(dom::NodeId el, std::string_view value, bool fire_events) {
    CallbackScope scope(*this);
    if (history_.empty() || !el) return false;
    Page& p = *history_[index_];
    if (!p.doc.is_valid(el) || !p.doc.node(el).is_element()) return false;
    p.doc.set_attribute(el, "value", value);
    mark_dirty(DirtyHint::kStyle);
    if (fire_events) {
        p.bindings->focus_element(el);
        DomEventInit ev;
        ev.bubbles = true;
        ev.cancelable = false;
        ev.trusted = true;
        p.bindings->dispatch_event(el, "input", ev);
        p.bindings->dispatch_event(el, "change", ev);
    }
    return true;
}

bool Tab::focus(dom::NodeId el) {
    CallbackScope scope(*this);
    if (history_.empty()) return false;
    return history_[index_]->bindings->focus_element(el);
}

void Tab::advance_time(double ms) {
    CallbackScope scope(*this);
    if (history_.empty() || ms < 0.0) return;
    Page* raw = history_[index_].get();
    raw->vm->run_event_loop(ms);
    if (index_ < history_.size() && history_[index_].get() == raw) {
        for (const auto& rej : raw->vm->unhandled_rejections) {
            if (std::find(page_errors_.begin(), page_errors_.end(), rej) == page_errors_.end())
                page_errors_.push_back(rej);
        }
    }
}

void Tab::run_until_idle(double max_advance_ms) {
    advance_time(max_advance_ms);
}

double Tab::now_ms() const {
    return history_.empty() ? 0.0 : history_[index_]->vm->now_ms();
}

js::EvalResult Tab::eval(std::string_view source) {
    CallbackScope scope(*this);
    if (history_.empty()) {
        js::EvalResult r;
        r.error = "no document loaded";
        return r;
    }
    Page& p = *history_[index_];
    profile::ScopedTimer timer(&profile::PipelineProfile::js_exec_ms);
    js::EvalResult r = p.vm->execute(source, "<eval>");
    if (!r.ok) page_errors_.push_back(r.error);
    p.vm->drain_microtasks();
    return r;
}

void Tab::resize_viewport(int width, int height) {
    opts_.viewport_width = std::max(1, width);
    opts_.viewport_height = std::max(1, height);
    if (!history_.empty()) {
        mark_dirty(DirtyHint::kLayout);
        history_[index_]->bindings->options().viewport_width = opts_.viewport_width;
        history_[index_]->bindings->options().viewport_height = opts_.viewport_height;
        history_[index_]->vm->global_object()->props.set("innerWidth", Property{Value(static_cast<double>(opts_.viewport_width))});
        history_[index_]->vm->global_object()->props.set("innerHeight", Property{Value(static_cast<double>(opts_.viewport_height))});
    }
}

dom::Document* Tab::document() { return history_.empty() ? nullptr : &history_[index_]->doc; }
js::Vm* Tab::vm() { return history_.empty() ? nullptr : history_[index_]->vm.get(); }
DomBindings* Tab::bindings() { return history_.empty() ? nullptr : history_[index_]->bindings.get(); }
const style::StyleTree* Tab::styles() {
    ensure_layout();
    return history_.empty() || !history_[index_]->style_tree ? nullptr : &*history_[index_]->style_tree;
}
const layout::LayoutTree* Tab::layout() {
    ensure_layout();
    return history_.empty() || !history_[index_]->layout_tree ? nullptr : &*history_[index_]->layout_tree;
}
const paint::DisplayList* Tab::display_list() {
    return history_.empty() || !history_[index_]->display_list ? nullptr
                                                              : &*history_[index_]->display_list;
}
const std::vector<std::string>& Tab::load_log() const {
    static const std::vector<std::string> kEmpty;
    return history_.empty() ? kEmpty : history_[index_]->load_log;
}

}  // namespace toy::browser

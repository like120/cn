// Phase 8 — Interactive browser Tab controller.
//
// Ties Phases 1–8 together into one embeddable engine object:
//   net::DocumentLoader -> dom::Document + js::Vm + DomBindings -> <script> execution
//   -> DOMContentLoaded / load -> lazy dirty style/layout/display-list pipeline
//   -> hit-test click / focus / form input / virtual-clock event loop
//   -> session history (back/forward keep each entry's live DOM + JS realm intact).
//
// Re-entrancy safety: script- or handler-initiated navigation (location.href,
// <a href> default action, history.back()) is deferred until the outermost JS
// callback unwinds, so a Page is never destroyed while its own bindings are on stack.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "toy/browser/dom_bindings.hpp"
#include "toy/net/document_loader.hpp"
#include "toy/paint/paint.hpp"
#include "toy/paint/png.hpp"

namespace toy::browser {

struct TabOptions {
    int viewport_width = 800;
    int viewport_height = 600;
    net::LoadOptions load_options{};
    net::PageLoadOptions page_options{};
    js::VmLimits vm_limits{};
    bool execute_scripts = true;
    size_t max_history = 32;
    std::shared_ptr<paint::FontManager> shared_fonts;  // share process-wide font cache across tabs
};

class Tab {
public:
    struct Stats {
        uint64_t style_builds = 0;
        uint64_t layout_builds = 0;
        uint64_t display_list_builds = 0;
        uint64_t rasterizations = 0;
        uint64_t mutations = 0;
        uint64_t skipped_layouts = 0;  // kStyle mutations whose layout inputs were unchanged
        uint64_t incremental_restyles = 0;  // in-place subtree restyles (inline style LCA only)
        uint64_t cached_frame_hits = 0;     // render_ref served retained frame with 0 raster work
        uint64_t dirty_rect_rasters = 0;    // partial-surface rasterizations (damage < full frame)
        uint64_t scripts_executed = 0;
    };

    explicit Tab(TabOptions opts = {});
    ~Tab();
    Tab(const Tab&) = delete;
    Tab& operator=(const Tab&) = delete;

    // ---- Navigation & session history ----
    bool navigate(std::string_view url);
    bool load_html(std::string_view html, std::string_view url = "about:blank");
    bool can_go_back() const { return index_ > 0 && index_ < history_.size(); }
    bool can_go_forward() const { return index_ + 1 < history_.size(); }
    bool back() { return go(-1); }
    bool forward() { return go(1); }
    bool go(int delta);
    bool reload();

    const std::string& url() const;
    std::string title() const;
    size_t history_size() const { return history_.size(); }
    size_t history_index() const { return index_; }

    // ---- Input & interaction ----
    // Hit-tests at viewport CSS coordinates; dispatches mousedown -> focus -> mouseup -> click.
    // Returns true if a DOM node was hit.
    bool click(double x, double y);
    // Clicks the center of an element's border box (scrolls it into view first if needed).
    bool click_element(dom::NodeId el);
    // Follows a link / button by selector (returns false if not found).
    bool click_selector(std::string_view selector);
    bool mouse_move(double x, double y);
    // Sets value on <input>/<textarea> and fires input + change.
    bool set_input_value(dom::NodeId el, std::string_view value, bool fire_events = true);
    bool focus(dom::NodeId el);
    bool scroll_to(double y);
    double scroll_y() const;

    // ---- Virtual clock & script evaluation ----
    void advance_time(double ms);
    void run_until_idle(double max_advance_ms = 1e9);
    double now_ms() const;
    js::EvalResult eval(std::string_view source);

    // ---- Lazy rendering pipeline ----
    void ensure_style();
    void ensure_layout();
    // Renders current viewport (or full document height when `full_page`).
    // Returns an owned copy of the retained frame surface.
    paint::Bitmap render(bool full_page = false);
    // Zero-copy borrowed view of the page's retained frame surface (valid until the next
    // render/mutation on this tab). Re-rasterizes only when layout/display-list/scroll changed.
    const paint::Bitmap& render_ref(bool full_page = false);
    // Saves PNG to `path` (creates parent directories); returns error string or "" on success.
    std::string save_png(const std::string& path, bool full_page = false);

    layout::Rect border_box_for(dom::NodeId el);  // viewport-relative (scroll-adjusted)
    const style::ComputedStyle* computed_style_for(dom::NodeId el);

    // ---- Introspection & diagnostics ----
    dom::Document* document();
    js::Vm* vm();
    DomBindings* bindings();
    const style::StyleTree* styles();
    const layout::LayoutTree* layout();
    const paint::DisplayList* display_list();
    std::shared_ptr<paint::FontManager> fonts() const { return fonts_; }
    const std::vector<std::string>& console_log() const { return console_log_; }
    const std::vector<std::string>& page_errors() const { return page_errors_; }
    const std::vector<std::string>& load_log() const;
    void clear_logs() { console_log_.clear(); page_errors_.clear(); }
    const Stats& stats() const { return stats_; }
    void resize_viewport(int width, int height);

private:
    struct Page {
        std::string url;
        std::string base_url;
        dom::Document doc;
        std::vector<style::ExternalSheet> external_sheets;
        std::unordered_map<uint32_t, css::Stylesheet> inline_style_sheets;
        std::unique_ptr<js::Vm> vm;
        std::unique_ptr<DomBindings> bindings;  // destroyed before vm (declared after vm)
        std::optional<style::StyleTree> style_tree;
        std::optional<layout::LayoutTree> layout_tree;
        std::optional<paint::DisplayList> display_list;
        std::vector<paint::PaintItemMeta> painted_meta;   // last painted frame's 40-B summaries
        std::vector<paint::PaintItemMeta> spare_meta;     // capacity-reusing shadow buffer
        uint64_t dl_generation = 0;
        int dl_width = 0;
        int dl_height = 0;
        paint::Bitmap frame;
        int frame_w = 0;
        int frame_h = 0;
        bool frame_full_page = false;
        bool frame_valid = false;
        double frame_scroll_y = 0.0;
        uint64_t painted_dl_generation = 0;
        DirtyHint dirty = DirtyHint::kLayout;
        dom::NodeId inline_style_lca = dom::kNullNode;
        bool inline_style_only = false;
        uint64_t last_notified_epoch = 0;
        std::unique_ptr<style::AuthorStyles> author_styles;
        double scroll_y = 0.0;
        js::Value history_state;
        std::vector<std::string> load_log;
    };

    enum class NavKind { kNavigate, kGo, kReload, kScrollFragment };
    struct PendingNav {
        NavKind kind = NavKind::kNavigate;
        std::string url;
        int delta = 0;
    };

    struct CallbackScope {
        Tab& tab;
        bool defer;
        explicit CallbackScope(Tab& t) : tab(t), defer(t.callback_depth_ == 0) { ++t.callback_depth_; }
        ~CallbackScope() {
            if (--tab.callback_depth_ == 0 && defer && !tab.flushing_nav_)
                tab.flush_pending_navigation();
        }
    };

    bool install_loaded_page(net::LoadedPage&& loaded, const std::string& requested_url);
    void run_page_scripts(Page& page);
    void finish_load(Page& page);
    void apply_fragment(Page& page, std::string_view fragment);
    void mark_dirty(DirtyHint hint);
    void mark_inline_style_dirty(dom::NodeId el);
    void request_navigate(const std::string& url);
    void request_history_go(int delta);
    void handle_push_state(js::Value state, const std::string& url, bool replace);
    void flush_pending_navigation();
    void attach_page_callbacks(Page& page);
    void reset_page_pipeline_after_viewport_change(Page& page);
    double max_scroll_y(Page& page);

    TabOptions opts_;
    std::shared_ptr<paint::FontManager> fonts_;
    paint::GlyphCache glyph_cache_;
    std::vector<std::unique_ptr<Page>> history_;
    size_t index_ = 0;
    int callback_depth_ = 0;
    std::optional<PendingNav> pending_nav_;
    bool flushing_nav_ = false;
    bool replace_on_install_ = false;
    std::vector<std::string> console_log_;
    std::vector<std::string> page_errors_;
    Stats stats_;
};

}  // namespace toy::browser

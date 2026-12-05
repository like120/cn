// Phase 10.2 — Lightweight opt-in steady_clock stage profiler.
//
// When no ScopedSession is active on the current thread (normal unit tests and
// non-bench CLI runs), stage boundaries perform at most one thread_local pointer
// read and ZERO steady_clock::now() calls inside per-element / per-glyph paths.
#pragma once

#include <chrono>
#include <cstdint>

namespace toy::profile {

struct PipelineProfile {
    // Non-overlapping pipeline stages (sum == engine work excluding disk I/O):
    double html_parse_ms = 0.0;      // HTML5 tokenizer + tree builder
    double css_parse_ms = 0.0;       // CSS Syntax L3 (<style> / <link> / @import)
    double style_rules_ms = 0.0;     // @media flattening + RuleSet bucket indexing
    double style_compute_ms = 0.0;   // cascade + var() + computed values + inheritance + StyleTree
    double layout_ms = 0.0;          // box construction + BFC/IFC layout
    double display_list_ms = 0.0;    // LayoutTree -> Appendix E DisplayList
    double rasterize_ms = 0.0;       // DisplayList -> premultiplied RGBA8 bitmap (TTF AA)
    double png_unpremul_ms = 0.0;    // premul RGBA8 -> straight RGBA8
    double png_encode_ms = 0.0;      // row filtering + DEFLATE + CRC32 + chunk framing
    double js_exec_ms = 0.0;         // script parse + execution + microtask checkpoints

    // Sub-timers (nested inside a stage above; NOT added again into total):
    double selector_match_ms = 0.0;  // inside style_compute_ms
    double layout_box_tree_ms = 0.0; // inside layout_ms (StyleTree -> unlaid-out box tree)
    double layout_ifc_ms = 0.0;      // inside layout_ms (top-level IFC passes, non-nested)
    double damage_diff_ms = 0.0;     // inside rasterize_ms (retained-frame damage computation)
    double png_filter_ms = 0.0;      // inside png_encode_ms (adaptive row filtering)
    double deflate_ms = 0.0;         // inside png_encode_ms
    double gc_ms = 0.0;              // mark-sweep pause time (subset of js_exec_ms when during JS)

    // Structural & work counters:
    uint64_t dom_nodes = 0;
    uint64_t dom_elements = 0;
    uint64_t css_rules = 0;
    uint64_t style_nodes = 0;
    uint64_t layout_boxes = 0;
    uint64_t display_items = 0;
    uint64_t rules_tested = 0;       // rule-level match attempts (UA + author)
    uint64_t rules_matched = 0;
    uint64_t selectors_tested = 0;   // individual complex-selector match attempts
    uint64_t cascade_records = 0;    // winning longhand declarations across all styled elements
    uint64_t gc_cycles = 0;
    double gc_max_pause_ms = 0.0;

    double total_ms() const {
        return html_parse_ms + css_parse_ms + style_rules_ms + style_compute_ms + layout_ms +
               display_list_ms + rasterize_ms + png_unpremul_ms + png_encode_ms + js_exec_ms;
    }
};

inline PipelineProfile*& active_slot() {
    static thread_local PipelineProfile* slot = nullptr;
    return slot;
}

inline PipelineProfile* active() { return active_slot(); }

class ScopedSession {
public:
    explicit ScopedSession(PipelineProfile& p) : prev_(active_slot()) { active_slot() = &p; }
    ~ScopedSession() { active_slot() = prev_; }
    ScopedSession(const ScopedSession&) = delete;
    ScopedSession& operator=(const ScopedSession&) = delete;

private:
    PipelineProfile* prev_;
};

using Clock = std::chrono::steady_clock;

inline double ms_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

inline double ms_since(Clock::time_point t0) { return ms_between(t0, Clock::now()); }

class ScopedTimer {
public:
    explicit ScopedTimer(double PipelineProfile::*field)
        : p_(active()), field_(field), t0_(p_ ? Clock::now() : Clock::time_point{}) {}
    ~ScopedTimer() { stop(); }
    void stop() {
        if (!p_) return;
        p_->*field_ += ms_since(t0_);
        p_ = nullptr;
    }
    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;

private:
    PipelineProfile* p_;
    double PipelineProfile::*field_;
    Clock::time_point t0_;
};

}  // namespace toy::profile

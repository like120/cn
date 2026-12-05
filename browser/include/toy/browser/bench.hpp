// Phase 10.2 — Deterministic pipeline benchmark pages & stage-timing harness.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "toy/layout/layout_tree.hpp"
#include "toy/util/profile.hpp"

namespace toy::browser {

// FNV-1a over every LayoutBox's type, parent, border_box, edges, baseline & text.
uint64_t layout_geometry_hash(const layout::LayoutTree& lt);

enum class BenchScale { kSmall, kMedium, kLarge };

struct BenchPage {
    std::string name;
    std::string description;
    std::string html;  // self-contained document (<style> + structured DOM + <script>)
};

// Generates reproducible real-structure pages:
//   small : ~200 DOM nodes / ~50 CSS rules   (article cards)
//   medium: ~2000 DOM nodes / ~500 CSS rules (nested display:flex dashboard)
//   large : ~20000 DOM nodes / ~2000 CSS rules (e-commerce repeated product list)
BenchPage generate_bench_page(BenchScale scale);

struct BenchResult {
    std::string name;
    std::string description;
    profile::PipelineProfile profile{};
    double wall_ms = 0.0;
    int width = 0;
    int height = 0;
    size_t png_bytes = 0;
    uint32_t pixel_crc32 = 0;   // exact straight-RGBA output identity check
    uint64_t layout_hash = 0;   // FNV-1a over every laid-out box geometry + type
    bool js_ok = true;
    std::string js_error;
};

BenchResult run_bench_once(std::string_view html, int width = 1280, int height = 2400);

// Best (minimum) of `runs` wall-clock iterations on identical inputs to reduce
// scheduler noise while keeping counters deterministic.
BenchResult run_bench_repeated(std::string_view html, int runs, int width = 1280, int height = 2400);

struct IncrementalResult {
    std::string name;
    double initial_style_ms = 0.0;
    double initial_layout_ms = 0.0;
    double color_update_total_ms = 0.0;  // style rebuild + diff + display list + raster
    double color_style_ms = 0.0;
    double color_display_list_ms = 0.0;
    double color_raster_ms = 0.0;
    uint64_t relayouts_on_color = 0;     // MUST be 0 (exact layout-input diff skip)
    uint64_t skipped_layouts_on_color = 0;
    uint64_t incremental_restyles_on_color = 0;
    double single_color_total_ms = 0.0;  // one element's inline color change + render
    double single_color_style_ms = 0.0;
    double single_color_raster_ms = 0.0;
    double single_damage_ms = 0.0;
    double single_color_dl_ms = 0.0;
    uint64_t single_dirty_rasters = 0;
    uint64_t single_relayouts = 0;
    uint64_t single_incremental_restyles = 0;
    double noop_100_writes_ms = 0.0;     // 100 identical inline style writes + render
    uint64_t noop_style_builds = 0;      // MUST be 0
    uint64_t noop_rasterizations = 0;    // 0 when retained frame is still valid
};

IncrementalResult run_incremental_color_bench(std::string_view name, std::string_view html,
                                              int width = 1280, int height = 2400);

struct GcScalePoint {
    size_t live_objects = 0;
    double last_pause_ms = 0.0;
    double max_pause_ms = 0.0;
    double avg_pause_ms = 0.0;
    uint64_t cycles = 0;
};

std::vector<GcScalePoint> run_gc_scaling_bench();

std::string format_bench_summary_table(const std::vector<BenchResult>& results);
std::string format_bench_stage_table(const BenchResult& r);

}  // namespace toy::browser

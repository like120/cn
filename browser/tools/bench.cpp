// Phase 10.2 — Reproducible pipeline benchmark CLI.
//
// Usage:
//   toy-bench [--runs=5] [--scale=all|small|medium|large] [--height=2400]
//             [--out=FILE] [--json=FILE] [--file=page.html]...
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "toy/browser/bench.hpp"

namespace {

std::string read_all(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_all(const std::string& path, const std::string& text) {
    std::filesystem::path p(path);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path());
    std::ofstream out(path, std::ios::binary);
    if (!out) throw std::runtime_error("cannot write " + path);
    out << text;
}

std::string json_escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else out += c;
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        int runs = 5;
        int height = 2400;
        std::string scale = "all";
        std::string out_path;
        std::string json_path;
        std::vector<std::string> files;
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--runs=", 0) == 0) runs = std::stoi(a.substr(7));
            else if (a.rfind("--scale=", 0) == 0) scale = a.substr(8);
            else if (a.rfind("--height=", 0) == 0) height = std::stoi(a.substr(9));
            else if (a.rfind("--out=", 0) == 0) out_path = a.substr(6);
            else if (a.rfind("--json=", 0) == 0) json_path = a.substr(7);
            else if (a.rfind("--file=", 0) == 0) files.push_back(a.substr(7));
            else if (a == "--help" || a == "-h") {
                std::cout << "toy-bench [--runs=5] [--scale=all|small|medium|large] "
                             "[--height=2400] [--out=FILE] [--json=FILE] [--file=page.html]...\n";
                return 0;
            } else {
                throw std::runtime_error("unknown argument: " + a);
            }
        }
        if (runs < 1) runs = 1;

        using toy::browser::BenchScale;
        std::vector<toy::browser::BenchPage> pages;
        if (scale == "all" || scale == "small") pages.push_back(toy::browser::generate_bench_page(BenchScale::kSmall));
        if (scale == "all" || scale == "medium") pages.push_back(toy::browser::generate_bench_page(BenchScale::kMedium));
        if (scale == "all" || scale == "large") pages.push_back(toy::browser::generate_bench_page(BenchScale::kLarge));

        std::vector<toy::browser::IncrementalResult> inc_results;
        std::vector<toy::browser::BenchResult> results;
        for (const auto& p : pages) {
            auto r = toy::browser::run_bench_repeated(p.html, runs, 1280, height);
            r.name = p.name;
            r.description = p.description;
            results.push_back(r);
        }
        for (const auto& f : files) {
            auto html = read_all(f);
            auto r = toy::browser::run_bench_repeated(html, runs, 1280, height);
            r.name = std::filesystem::path(f).filename().string();
            r.description = f;
            results.push_back(r);
        }

        std::ostringstream report;
        report << "# Phase 10.2 Pipeline Benchmark (best-of-" << runs << ", 1280x" << height << ")\n\n";
        report << toy::browser::format_bench_summary_table(results) << "\n";
        for (const auto& r : results) {
            report << toy::browser::format_bench_stage_table(r) << "\n";
        }

        report << "## Incremental updates (inline-style LCA restyle + exact layout skip)\n\n";
        report << "| page | initial style (ms) | all-prices total (ms) | all style+rules (ms) | "
                  "DL (ms) | raster (ms) | relayouts | single-node total (ms) | single style (ms) | "
                  "single DL (ms) | single dmg (ms) | single raster (ms) | single partial | "
                  "single relayouts | 100 no-op writes (ms) | no-op builds | no-op rasters |\n";
        report << "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n";
        report << std::fixed << std::setprecision(3);
        for (const auto& p : pages) {
            auto inc = toy::browser::run_incremental_color_bench(p.name, p.html, 1280, height);
            report << "| " << inc.name << " | " << inc.initial_style_ms << " | "
                   << inc.color_update_total_ms << " | " << inc.color_style_ms << " | "
                   << inc.color_display_list_ms << " | " << inc.color_raster_ms << " | "
                   << inc.relayouts_on_color << " | " << inc.single_color_total_ms << " | "
                   << inc.single_color_style_ms << " | " << inc.single_color_dl_ms << " | "
                   << inc.single_damage_ms << " | " << inc.single_color_raster_ms << " | "
                   << inc.single_dirty_rasters << " | "
                   << inc.single_relayouts << " | " << inc.noop_100_writes_ms << " | "
                   << inc.noop_style_builds << " | " << inc.noop_rasterizations << " |\n";
            inc_results.push_back(inc);
        }

        report << "\n## JS Mark-Sweep GC pause vs live object graph\n\n";
        report << "| live rooted objects | cycles | avg pause (ms) | max pause (ms) |\n";
        report << "|---:|---:|---:|---:|\n";
        auto gc_points = toy::browser::run_gc_scaling_bench();
        for (const auto& g : gc_points) {
            report << "| " << g.live_objects << " | " << g.cycles << " | " << g.avg_pause_ms
                   << " | " << g.max_pause_ms << " |\n";
        }

        std::cout << report.str();
        if (!out_path.empty()) write_all(out_path, report.str());
        if (!json_path.empty()) {
            std::ostringstream js;
            js << std::fixed << std::setprecision(6) << "{\n  \"runs\": " << runs << ",\n  \"results\": [\n";
            for (size_t i = 0; i < results.size(); ++i) {
                const auto& r = results[i];
                const auto& p = r.profile;
                js << "    {\"name\":\"" << json_escape(r.name) << "\","
                   << "\"dom_nodes\":" << p.dom_nodes << ",\"dom_elements\":" << p.dom_elements
                   << ",\"css_rules\":" << p.css_rules << ",\"total_ms\":" << p.total_ms()
                   << ",\"wall_ms\":" << r.wall_ms
                   << ",\"html_parse_ms\":" << p.html_parse_ms << ",\"css_parse_ms\":" << p.css_parse_ms
                   << ",\"style_rules_ms\":" << p.style_rules_ms << ",\"style_compute_ms\":" << p.style_compute_ms
                   << ",\"layout_ms\":" << p.layout_ms << ",\"display_list_ms\":" << p.display_list_ms
                   << ",\"rasterize_ms\":" << p.rasterize_ms << ",\"png_unpremul_ms\":" << p.png_unpremul_ms
                   << ",\"png_encode_ms\":" << p.png_encode_ms << ",\"png_filter_ms\":" << p.png_filter_ms
                   << ",\"deflate_ms\":" << p.deflate_ms
                   << ",\"js_exec_ms\":" << p.js_exec_ms << ",\"gc_ms\":" << p.gc_ms
                   << ",\"selector_match_ms\":" << p.selector_match_ms
                   << ",\"layout_box_tree_ms\":" << p.layout_box_tree_ms
                   << ",\"layout_ifc_ms\":" << p.layout_ifc_ms
                   << ",\"damage_diff_ms\":" << p.damage_diff_ms
                   << ",\"selectors_tested\":" << p.selectors_tested
                   << ",\"rules_tested\":" << p.rules_tested << ",\"rules_matched\":" << p.rules_matched
                   << ",\"cascade_records\":" << p.cascade_records << ",\"layout_boxes\":" << p.layout_boxes
                   << ",\"display_items\":" << p.display_items << ",\"gc_cycles\":" << p.gc_cycles
                   << ",\"gc_max_pause_ms\":" << p.gc_max_pause_ms << ",\"png_bytes\":" << r.png_bytes
                   << ",\"pixel_crc32\":" << r.pixel_crc32 << ",\"layout_hash\":" << r.layout_hash << "}"
                   << (i + 1 < results.size() ? ",\n" : "\n");
            }
            js << "  ],\n  \"incremental\": [\n";
            for (size_t i = 0; i < inc_results.size(); ++i) {
                const auto& in = inc_results[i];
                js << "    {\"name\":\"" << json_escape(in.name) << "\","
                   << "\"all_prices_total_ms\":" << in.color_update_total_ms
                   << ",\"all_style_ms\":" << in.color_style_ms
                   << ",\"all_dl_ms\":" << in.color_display_list_ms
                   << ",\"all_raster_ms\":" << in.color_raster_ms
                   << ",\"relayouts\":" << in.relayouts_on_color
                   << ",\"single_total_ms\":" << in.single_color_total_ms
                   << ",\"single_style_ms\":" << in.single_color_style_ms
                   << ",\"single_dl_ms\":" << in.single_color_dl_ms
                   << ",\"single_raster_ms\":" << in.single_color_raster_ms
                   << ",\"single_damage_ms\":" << in.single_damage_ms
                   << ",\"single_dirty_rasters\":" << in.single_dirty_rasters
                   << ",\"noop_100_ms\":" << in.noop_100_writes_ms
                   << ",\"noop_style_builds\":" << in.noop_style_builds
                   << ",\"noop_rasterizations\":" << in.noop_rasterizations << "}"
                   << (i + 1 < inc_results.size() ? ",\n" : "\n");
            }
            js << "  ],\n  \"gc_scaling\": [\n";
            for (size_t i = 0; i < gc_points.size(); ++i) {
                const auto& g = gc_points[i];
                js << "    {\"live_objects\":" << g.live_objects << ",\"avg_pause_ms\":" << g.avg_pause_ms
                   << ",\"max_pause_ms\":" << g.max_pause_ms << "}"
                   << (i + 1 < gc_points.size() ? ",\n" : "\n");
            }
            js << "  ]\n}\n";
            write_all(json_path, js.str());
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "bench error: " << e.what() << "\n";
        return 1;
    }
}

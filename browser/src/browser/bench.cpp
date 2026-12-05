#include "toy/browser/bench.hpp"

#include <algorithm>
#include <charconv>
#include <iomanip>
#include <memory>
#include <sstream>

#include "toy/browser/tab.hpp"
#include "toy/paint/png.hpp"

namespace toy::browser {

namespace {

uint64_t fnv1a_append(uint64_t h, const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

}  // namespace

uint64_t layout_geometry_hash(const layout::LayoutTree& lt) {
    uint64_t h = 14695981039346656037ULL;
    for (const auto& b : lt.boxes()) {
        h = fnv1a_append(h, &b.type, sizeof(b.type));
        h = fnv1a_append(h, &b.parent, sizeof(b.parent));
        h = fnv1a_append(h, &b.border_box, sizeof(b.border_box));
        h = fnv1a_append(h, &b.margin, sizeof(b.margin));
        h = fnv1a_append(h, &b.border, sizeof(b.border));
        h = fnv1a_append(h, &b.padding, sizeof(b.padding));
        h = fnv1a_append(h, &b.baseline, sizeof(b.baseline));
        h = fnv1a_append(h, b.text.data(), b.text.size());
    }
    return h;
}

namespace {

std::shared_ptr<paint::FontManager>& bench_fonts() {
    static std::shared_ptr<paint::FontManager> fonts = std::make_shared<paint::FontManager>();
    return fonts;
}

void append_num(std::string& s, size_t n) {
    char buf[24];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), n);
    (void)ec;
    s.append(buf, static_cast<size_t>(ptr - buf));
}

TabOptions make_tab_opts(int width, int height) {
    TabOptions opts;
    opts.viewport_width = width;
    opts.viewport_height = height;
    opts.vm_limits.max_steps = 50'000'000;
    opts.shared_fonts = bench_fonts();
    return opts;
}

}  // namespace

BenchPage generate_bench_page(BenchScale scale) {
    size_t sections = 2, cards_per_section = 10, rules = 50;
    BenchPage page;
    switch (scale) {
        case BenchScale::kSmall:
            sections = 2;
            cards_per_section = 10;
            rules = 50;
            page.name = "small";
            page.description = "~200 DOM nodes / 50 CSS rules (article cards)";
            break;
        case BenchScale::kMedium:
            sections = 20;
            cards_per_section = 10;
            rules = 500;
            page.name = "medium";
            page.description = "~2k DOM nodes / 500 CSS rules (nested dashboard panels)";
            break;
        case BenchScale::kLarge:
            sections = 200;
            cards_per_section = 10;
            rules = 2000;
            page.name = "large";
            page.description = "~20k DOM nodes / 2k CSS rules (e-commerce product list)";
            break;
    }

    std::string css;
    css.reserve(static_cast<size_t>(rules) * 140);
    css += R"CSS(
:root { --brand: #1d4ed8; --muted: #64748b; --gap: 8px; font-size: 14px; }
body { margin: 0; padding: 12px; font-family: sans-serif; color: #1e293b; background: #f8fafc; }
header.top { border-bottom: 2px solid var(--brand); padding: 8px 0; margin-bottom: var(--gap); }
header.top h1 { margin: 0 0 4px; font-size: 22px; color: var(--brand); }
section.shelf { border: 1px solid #cbd5e1; padding: 8px; margin-bottom: 8px; background: #ffffff; }
section.shelf > h2 { font-size: 16px; margin: 0 0 6px; color: #0f172a; }
ul.grid { list-style: none; margin: 0; padding: 0; }
li.card { display: inline-block; vertical-align: top; width: 220px; margin: 4px; padding: 8px;
          border: 1px solid #e2e8f0; background: #ffffff; }
li.card h3 { font-size: 14px; margin: 0 0 4px; color: #111827; }
li.card p.desc { margin: 0 0 4px; font-size: 12px; line-height: 18px; color: var(--muted); }
li.card span.price { font-weight: 700; color: #b91c1c; }
li.card .meta em { font-style: normal; color: currentcolor; }
li.card:nth-child(2n+1) { border-left: 3px solid var(--brand); }
li.card:hover { background: #eff6ff; }
a.buy { color: var(--brand); text-decoration: underline; }
.never-parent .leaf { color: #ff00ff; padding: 99px; }
:is(li.card, section.shelf) [data-badge="hot"] { background: #fee2e2; color: #991b1b; }
:where(.card) strong { font-weight: 700; }
)CSS";
    // Realistic long-tail stylesheet: category classes, tone vars, ID rules, descendant & sibling rules.
    for (size_t i = 0; i < rules; ++i) {
        const unsigned r = static_cast<unsigned>((i * 37 + 23) % 200 + 20);
        const unsigned g = static_cast<unsigned>((i * 61 + 71) % 200 + 20);
        const unsigned b = static_cast<unsigned>((i * 97 + 13) % 200 + 20);
        switch (i % 8) {
            case 0:
                css += ".tone-" + std::to_string(i) + " { --chip: rgb(" + std::to_string(r) + "," +
                       std::to_string(g) + "," + std::to_string(b) + "); }\n";
                break;
            case 1:
                css += ".cat-" + std::to_string(i % 64) + " > h3 { border-bottom: 1px solid rgb(" +
                       std::to_string(r) + "," + std::to_string(g) + "," + std::to_string(b) +
                       "); }\n";
                break;
            case 2:
                css += "#sec-" + std::to_string(i % sections) + " .badge-" + std::to_string(i % 32) +
                       " { color: rgb(" + std::to_string(r) + "," + std::to_string(g) + "," +
                       std::to_string(b) + "); }\n";
                break;
            case 3:
                css += ".missing-" + std::to_string(i) + " .card span.price { font-size: 19px; }\n";
                break;
            case 4:
                css += "li.card + li.card .k-" + std::to_string(i % 40) +
                       " { padding-left: 2px; }\n";
                break;
            case 5:
                css += "[data-rank=\"" + std::to_string(i % 50) + "\"] .meta { color: rgb(" +
                       std::to_string(r) + "," + std::to_string(g) + "," + std::to_string(b) +
                       "); }\n";
                break;
            case 6:
                css += "section.shelf > ul > li.card .chip-" + std::to_string(i % 16) +
                       " { background: var(--chip, #f1f5f9); }\n";
                break;
            default:
                css += ".promo-" + std::to_string(i) + ":not(.disabled) { margin-top: 2px; }\n";
                break;
        }
    }

    std::string body;
    body.reserve(sections * cards_per_section * 520);
    body += "<header class=\"top\"><h1>Toy Browser Bench Store</h1>"
            "<p>Deterministic layout &amp; cascade workload</p></header>\n";
    for (size_t s = 0; s < sections; ++s) {
        body += "<section class=\"shelf\" id=\"sec-";
        append_num(body, s);
        body += "\"><h2>Category ";
        append_num(body, s);
        body += "</h2><ul class=\"grid\">\n";
        for (size_t c = 0; c < cards_per_section; ++c) {
            const size_t idx = s * cards_per_section + c;
            body += "<li class=\"card tone-";
            append_num(body, (idx * 8) % rules);
            body += " cat-";
            append_num(body, idx % 64);
            body += "\" data-rank=\"";
            append_num(body, idx % 50);
            body += "\"><h3 class=\"k-";
            append_num(body, idx % 40);
            body += "\">Product ";
            append_num(body, idx);
            body += "</h3><p class=\"desc\">Fast <strong>deterministic</strong> rendering "
                    "with <em>inline</em> flow content.</p>"
                    "<div class=\"meta\"><span class=\"price\">$";
            append_num(body, 10 + (idx % 90));
            body += ".99</span> <span class=\"chip-";
            append_num(body, idx % 16);
            body += " badge-";
            append_num(body, idx % 32);
            body += "\" data-badge=\"hot\">Hot</span> <a class=\"buy\" href=\"#sec-";
            append_num(body, s);
            body += "\">Buy</a></div></li>\n";
        }
        body += "</ul></section>\n";
    }
    body += R"HTML(<div id="status">ready</div>
<script>
(() => {
  const cards = document.querySelectorAll('li.card');
  let sum = 0;
  for (let i = 0; i < cards.length; i++) sum += cards[i].tagName.length;
  const churn = [];
  for (let i = 0; i < 3000; i++) {
    const o = { idx: i, tag: 'n' + (i % 17), box: [i, i + 1, i + 2] };
    if (i % 64 === 0) churn.push(o);
  }
  Promise.resolve(sum + churn.length).then(v => {
    document.getElementById('status').textContent = 'cards=' + v;
    document.documentElement.setAttribute('data-ready', '1');
  });
})();
</script>
)HTML";

    page.html = "<!doctype html><html><head><meta charset=\"utf-8\"><style>" + css +
                "</style></head><body>" + body + "</body></html>";
    return page;
}

BenchResult run_bench_once(std::string_view html, int width, int height) {
    bench_fonts();  // ensure process font cache is warm (font disk I/O excluded from stage sum)
    BenchResult r;
    r.width = width;
    r.height = height;
    profile::ScopedSession session(r.profile);

    const auto wall_t0 = profile::Clock::now();
    Tab tab(make_tab_opts(width, height));
    tab.load_html(html, "https://bench.local/");
    for (const auto& e : tab.page_errors()) {
        r.js_ok = false;
        if (!r.js_error.empty()) r.js_error += "; ";
        r.js_error += e;
    }
    if (auto* doc = tab.document()) {
        r.profile.dom_nodes = doc->allocated_node_count();
        for (dom::NodeId id : doc->descendants(doc->root(), true)) {
            if (doc->node(id).is_element()) ++r.profile.dom_elements;
        }
    }

    const paint::Bitmap& bmp = tab.render_ref(false);
    if (auto* st = tab.styles()) r.profile.style_nodes = st->nodes().size();
    if (auto* lt = tab.layout()) r.profile.layout_boxes = lt->boxes().size();
    if (auto* dl = tab.display_list()) r.profile.display_items = dl->items.size();

    // Reuse staging buffer across same-size iterations (mirrors a persistent browser
    // framebuffer export buffer; avoids re-faulting 12 MiB of fresh pages every run).
    thread_local std::vector<uint8_t> straight;
    {
        profile::ScopedTimer timer(&profile::PipelineProfile::png_unpremul_ms);
        bmp.to_straight_rgba(straight);
    }
    auto png = paint::encode_png_rgba8(bmp.width(), bmp.height(), straight);
    r.png_bytes = png.size();
    r.pixel_crc32 = paint::crc32(straight);
    if (auto* lt = tab.layout()) r.layout_hash = layout_geometry_hash(*lt);
    if (auto* vm = tab.vm()) {
        r.profile.gc_cycles = vm->gc_cycles();
        r.profile.gc_max_pause_ms = vm->gc_max_pause_ms();
    }
    r.wall_ms = profile::ms_since(wall_t0);
    return r;
}

BenchResult run_bench_repeated(std::string_view html, int runs, int width, int height) {
    if (runs < 1) runs = 1;
    BenchResult best = run_bench_once(html, width, height);
    for (int i = 1; i < runs; ++i) {
        BenchResult cur = run_bench_once(html, width, height);
        if (cur.wall_ms < best.wall_ms) best = cur;
    }
    return best;
}

IncrementalResult run_incremental_color_bench(std::string_view name, std::string_view html,
                                              int width, int height) {
    bench_fonts();
    IncrementalResult out;
    out.name = name;
    profile::PipelineProfile prof;
    profile::ScopedSession session(prof);
    Tab tab(make_tab_opts(width, height));
    tab.load_html(html, "https://bench.local/");
    (void)tab.render_ref(false);
    out.initial_style_ms = prof.style_compute_ms;
    out.initial_layout_ms = prof.layout_ms;

    const uint64_t layout_builds_before = tab.stats().layout_builds;
    const uint64_t skipped_before = tab.stats().skipped_layouts;

    profile::PipelineProfile color_prof;
    profile::ScopedSession color_session(color_prof);
    const auto t0 = profile::Clock::now();
    auto r = tab.eval("document.querySelectorAll('li.card .price').forEach"
                      "((el, i) => { el.style.color = i % 2 ? '#0f766e' : '#b91c1c'; });");
    (void)r;
    (void)tab.render_ref(false);
    out.color_update_total_ms = profile::ms_since(t0);
    out.color_style_ms = color_prof.style_compute_ms + color_prof.style_rules_ms;
    out.color_display_list_ms = color_prof.display_list_ms;
    out.color_raster_ms = color_prof.rasterize_ms;
    out.relayouts_on_color = tab.stats().layout_builds - layout_builds_before;
    out.skipped_layouts_on_color = tab.stats().skipped_layouts - skipped_before;
    out.incremental_restyles_on_color = tab.stats().incremental_restyles;

    // Single-element color change: LCA is one <span>, so restyle touches 1 StyleNode.
    {
        profile::PipelineProfile single_prof;
        profile::ScopedSession single_session(single_prof);
        const uint64_t lb = tab.stats().layout_builds;
        const uint64_t ir = tab.stats().incremental_restyles;
        const uint64_t dr = tab.stats().dirty_rect_rasters;
        const auto s0 = profile::Clock::now();
        (void)tab.eval("document.querySelector('li.card .price').style.color = '#0369a1';");
        (void)tab.render_ref(false);
        out.single_color_total_ms = profile::ms_since(s0);
        out.single_color_style_ms = single_prof.style_compute_ms + single_prof.style_rules_ms;
        out.single_color_raster_ms = single_prof.rasterize_ms;
        out.single_damage_ms = single_prof.damage_diff_ms;
        out.single_color_dl_ms = single_prof.display_list_ms;
        out.single_dirty_rasters = tab.stats().dirty_rect_rasters - dr;
        out.single_relayouts = tab.stats().layout_builds - lb;
        out.single_incremental_restyles = tab.stats().incremental_restyles - ir;
    }

    // 100 identical-value writes: must not invalidate style at all.
    {
        const uint64_t sb = tab.stats().style_builds;
        const uint64_t rb = tab.stats().rasterizations;
        const auto n0 = profile::Clock::now();
        (void)tab.eval("const el = document.querySelector('li.card .price');"
                       "for (let i = 0; i < 100; i++) el.style.color = '#0369a1';");
        (void)tab.render_ref(false);
        out.noop_100_writes_ms = profile::ms_since(n0);
        out.noop_style_builds = tab.stats().style_builds - sb;
        out.noop_rasterizations = tab.stats().rasterizations - rb;
    }
    return out;
}

std::vector<GcScalePoint> run_gc_scaling_bench() {
    std::vector<GcScalePoint> points;
    for (size_t n : {size_t{1000}, size_t{5000}, size_t{20000}, size_t{50000}, size_t{100000}}) {
        js::VmLimits limits;
        limits.max_steps = 200'000'000;
        limits.max_array_length = 1'000'000;
        limits.gc_threshold_bytes = 512u * 1024u * 1024u;  // manual collections below
        js::Vm vm(limits);
        std::string src = "globalThis.keep = []; for (let i = 0; i < " + std::to_string(n) +
                          "; i++) { keep.push({ id: i, name: 'obj-' + (i % 32), child: { p: i, q: [i] } }); }"
                          "for (let j = 0; j < 20000; j++) { ({ tmp: j, arr: [j, j+1] }); }";
        auto r = vm.execute(src, "<gc-bench>");
        (void)r;
        GcScalePoint pt;
        pt.live_objects = n;
        constexpr int kCycles = 12;
        for (int c = 0; c < kCycles; ++c) {
            vm.execute("for (let j = 0; j < 5000; j++) { ({ tmp: j, s: 'g' + j }); }",
                       "<gc-churn>");
            vm.collect_garbage();
            pt.avg_pause_ms += vm.gc_last_pause_ms();
            if (vm.gc_last_pause_ms() > pt.max_pause_ms) pt.max_pause_ms = vm.gc_last_pause_ms();
        }
        pt.avg_pause_ms /= kCycles;
        pt.last_pause_ms = vm.gc_last_pause_ms();
        pt.cycles = vm.gc_cycles();
        points.push_back(pt);
    }
    return points;
}

std::string format_bench_summary_table(const std::vector<BenchResult>& results) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(2);
    os << "| page | DOM nodes | elems | rules | total (ms) | style (ms) | layout (ms) | "
          "DL (ms) | raster (ms) | PNG (ms) | rules tested | PNG KiB | CRC32 |\n";
    os << "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|\n";
    for (const auto& r : results) {
        const auto& p = r.profile;
        os << "| " << r.name << " | " << p.dom_nodes << " | " << p.dom_elements << " | "
           << p.css_rules << " | " << p.total_ms() << " | "
           << (p.style_rules_ms + p.style_compute_ms) << " | " << p.layout_ms << " | "
           << p.display_list_ms << " | " << p.rasterize_ms << " | "
           << (p.png_unpremul_ms + p.png_encode_ms) << " | " << p.rules_tested << " | "
           << (r.png_bytes / 1024.0) << " | 0x" << std::hex << r.pixel_crc32 << std::dec << " |\n";
    }
    return os.str();
}

std::string format_bench_stage_table(const BenchResult& r) {
    std::ostringstream os;
    const auto& p = r.profile;
    const double total = p.total_ms();
    os << std::fixed << std::setprecision(3);
    os << "### " << r.name << " — " << r.description << "\n";
    os << "| stage | ms | share |\n|---|---:|---:|\n";
    auto row = [&](const std::string& label, double ms) {
        os << "| " << label << " | " << ms << " | "
           << std::setprecision(1) << (total > 0 ? ms * 100.0 / total : 0.0) << "%"
           << std::setprecision(3) << " |\n";
    };
    auto subrow = [&](const std::string& label, double ms, double parent_ms) {
        os << "| ↳ " << label << " | " << ms << " | "
           << std::setprecision(1) << (parent_ms > 0 ? ms * 100.0 / parent_ms : 0.0)
           << "% of parent" << std::setprecision(3) << " |\n";
    };
    row("html_parse", p.html_parse_ms);
    row("css_parse", p.css_parse_ms);
    row("style_rules", p.style_rules_ms);
    row("style_compute", p.style_compute_ms);
    subrow("selector_match", p.selector_match_ms, p.style_compute_ms);
    row("layout", p.layout_ms);
    subrow("layout_box_tree", p.layout_box_tree_ms, p.layout_ms);
    subrow("layout_ifc", p.layout_ifc_ms, p.layout_ms);
    row("display_list", p.display_list_ms);
    row("rasterize", p.rasterize_ms);
    subrow("damage_diff", p.damage_diff_ms, p.rasterize_ms);
    row("png_unpremul", p.png_unpremul_ms);
    row("png_encode", p.png_encode_ms);
    subrow("png_filter", p.png_filter_ms, p.png_encode_ms);
    subrow("deflate", p.deflate_ms, p.png_encode_ms);
    row("js_exec (incl. GC " + std::to_string(p.gc_ms) + " ms)", p.js_exec_ms);
    os << "| **sum** | **" << total << "** | 100.0% |\n";
    os << "wall_ms=" << r.wall_ms << " rules_tested=" << p.rules_tested
       << " rules_matched=" << p.rules_matched << " cascade_records=" << p.cascade_records
       << " layout_boxes=" << p.layout_boxes << " gc_cycles=" << p.gc_cycles
       << " gc_max_pause_ms=" << p.gc_max_pause_ms << " layout_hash=0x" << std::hex
       << r.layout_hash << std::dec << "\n";
    return os.str();
}

}  // namespace toy::browser

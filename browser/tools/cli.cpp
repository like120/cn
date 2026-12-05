// toy-browser CLI — cumulative entry point across all phases.
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "toy/browser/tab.hpp"
#include "toy/css/parser.hpp"
#include "toy/dom/document.hpp"
#include "toy/html/parser.hpp"
#include "toy/layout/layout_tree.hpp"
#include "toy/net/document_loader.hpp"
#include "toy/net/loader.hpp"
#include "toy/net/static_server.hpp"
#include "toy/net/url.hpp"
#include "toy/paint/paint.hpp"
#include "toy/paint/png.hpp"
#include "toy/paint/ttf.hpp"
#include "toy/style/style_tree.hpp"

namespace fs = std::filesystem;

namespace {

std::string read_file(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) throw std::runtime_error("cannot open file: " + path);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

void write_output(const std::string& rel_path, const std::string& content) {
    const fs::path path = fs::path("out") / rel_path;
    fs::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::binary);
    ofs << content;
    std::cout << "wrote " << path.string() << " (" << content.size() << " bytes)\n";
}

int demo_phase1() {
    toy::dom::Document doc;
    auto html = doc.create_element("html");
    auto body = doc.create_element("body");
    auto h1 = doc.create_element("h1");
    auto ul = doc.create_element("ul");
    doc.append_child(doc.root(), html);
    doc.append_child(html, body);
    doc.append_child(body, h1);
    doc.append_child(h1, doc.create_text("Toy Browser Engine — Phase 1"));
    doc.set_attribute(ul, "class", "toc");
    doc.append_child(body, ul);
    for (const char* item : {"DOM Arena", "HTML Parser", "CSSOM", "Layout & Paint"}) {
        auto li = doc.create_element("li");
        doc.append_child(li, doc.create_text(item));
        doc.append_child(ul, li);
    }
    write_output("phase1-dom.txt", doc.to_debug_tree() + "\nSerialized:\n" + doc.serialize_html(doc.root()) + "\n");
    return 0;
}

int demo_phase2() {
    const std::string source = read_file("examples/phase2-dom.html");
    toy::html::TreeBuilder builder(source);
    toy::dom::Document doc = builder.parse();
    std::ostringstream report;
    report << "quirks_mode=" << (builder.quirks_mode() ? "true" : "false")
           << " parse_errors=" << builder.parse_errors()
           << " nodes=" << doc.allocated_node_count() << "\n"
           << "validate=\"" << doc.validate() << "\"\n\n"
           << doc.to_debug_tree();
    write_output("phase2-dom.txt", report.str());
    return 0;
}

int demo_phase3() {
    auto sheet = toy::css::parse_css(read_file("examples/phase3-styles.css"),
                                     "examples/phase3-styles.css");
    std::ostringstream report;
    report << toy::css::stylesheet_to_debug_string(sheet) << "\n";
    for (double vw : {480.0, 1024.0}) {
        auto active = toy::css::collect_active_rules(sheet, 1, vw, 800);
        report << "Viewport " << vw << "px -> " << active.size()
               << " active style rules (cascade order):";
        for (const auto& r : active) report << " " << r.cascade_order;
        report << "\n";
    }
    write_output("phase3-cssom.txt", report.str());
    return 0;
}

int demo_phase4() {
    auto doc = toy::html::TreeBuilder(read_file("examples/phase4-page.html")).parse();
    toy::style::StyleContext ctx;
    ctx.viewport_width = 960;
    ctx.viewport_height = 640;
    auto styles = toy::style::build_style_tree(doc, {}, ctx);
    write_output("phase4-style-tree.txt", styles.to_debug_tree());
    return 0;
}

int demo_phase5() {
    auto doc = toy::html::TreeBuilder(read_file("examples/phase5-layout.html")).parse();
    toy::style::StyleContext ctx;
    ctx.viewport_width = 900;
    ctx.viewport_height = 700;
    auto styles = toy::style::build_style_tree(doc, {}, ctx);
    toy::layout::BuiltinTextMeasurer measurer;
    toy::layout::LayoutOptions lopts;
    lopts.viewport_width = 900;
    lopts.viewport_height = 700;
    auto layout = toy::layout::build_and_layout(styles, measurer, lopts);
    write_output("phase5-layout.txt", layout.to_debug_tree());
    write_output("phase5-wireframe.svg", toy::layout::layout_tree_to_wireframe_svg(layout));
    return 0;
}

int demo_phase6() {
    auto doc = toy::html::TreeBuilder(read_file("examples/phase6-paint.html")).parse();
    constexpr int kW = 800;
    int kH = 940;
    toy::style::StyleContext ctx;
    ctx.viewport_width = kW;
    ctx.viewport_height = kH;
    auto styles = toy::style::build_style_tree(doc, {}, ctx);

    auto fonts = std::make_shared<toy::paint::FontManager>();
    toy::paint::TrueTypeTextMeasurer measurer(fonts);
    toy::layout::LayoutOptions lopts;
    lopts.viewport_width = kW;
    lopts.viewport_height = kH;
    auto layout = toy::layout::build_and_layout(styles, measurer, lopts);
    kH = std::max(kH, static_cast<int>(std::ceil(layout.document_height())));

    toy::paint::GlyphCache cache;
    auto dl = toy::paint::build_display_list(layout, kW, kH);
    write_output("phase6-display-list.txt", dl.to_debug_string());
    auto bmp = toy::paint::render_page(layout, kW, kH, *fonts, {}, &cache);
    const auto straight = bmp.to_straight_rgba();
    const auto png = toy::paint::encode_png_rgba8(bmp.width(), bmp.height(), straight);
    std::string err;
    if (!toy::paint::write_file_bytes("out/phase6-page.png", png, &err)) {
        std::cerr << "error: " << err << "\n";
        return 1;
    }
    std::cout << "wrote out/phase6-page.png (" << png.size() << " bytes, " << fonts->loaded_font_count()
              << " TTF faces, " << cache.size() << " cached glyphs)\n";
    return 0;
}

std::string save_png(const toy::paint::Bitmap& bmp, const std::string& path) {
    const auto straight = bmp.to_straight_rgba();
    const auto png = toy::paint::encode_png_rgba8(bmp.width(), bmp.height(), straight);
    std::string err;
    if (!toy::paint::write_file_bytes(path, png, &err)) throw std::runtime_error(err);
    return "wrote " + path + " (" + std::to_string(png.size()) + " bytes)";
}

std::string render_loaded_page(const toy::net::LoadedPage& page, int vw, int vh,
                               const std::string& png_path) {
    toy::style::StyleContext ctx;
    ctx.viewport_width = vw;
    ctx.viewport_height = vh;
    auto styles = page.build_styles(ctx);
    auto fonts = std::make_shared<toy::paint::FontManager>();
    toy::paint::TrueTypeTextMeasurer measurer(fonts);
    toy::layout::LayoutOptions lopts;
    lopts.viewport_width = vw;
    lopts.viewport_height = vh;
    auto layout = toy::layout::build_and_layout(styles, measurer, lopts);
    const int out_h = std::max(vh, static_cast<int>(std::ceil(layout.document_height())));
    auto bmp = toy::paint::render_page(layout, vw, out_h, *fonts);
    return save_png(bmp, png_path);
}

int demo_phase7() {
    std::string report = "=== Phase 7: HTTP/1.1 + file:// Sandbox + @import Graph ===\n\n";

    // 1) Loopback HTTP site with 302 redirect, nested @import, gzip CSS & <style>@import.
    toy::net::StaticSiteServer srv;
    srv.add_page("/index.html", "text/html; charset=utf-8", R"HTML(<!doctype html>
      <html><head><meta charset="utf-8"><title>Phase 7 — HTTP Site</title>
        <link rel="stylesheet" href="/legacy/theme.css">
        <style>@import "/css/badge.css"; body { padding-top: 4px; }</style>
      </head><body>
        <h1>Phase 7: Resource Loader</h1>
        <p class="lede">Loaded over loopback HTTP/1.1 from <code id="origin">127.0.0.1</code>.</p>
        <div class="card">
          <h2>Dependency Graph Verified</h2>
          <ul>
            <li><code>/legacy/theme.css</code> → <b>302 Found</b> → <code>/css/main.css</code></li>
            <li><code>main.css</code> @imports <code>palette.css</code> (relative to CSS URL)</li>
            <li><code>main.css</code> @imports <code>print.css</code> with <code>print</code> media (skipped on screen)</li>
            <li><code>extra.css</code> delivered with <code>Content-Encoding: gzip</code></li>
            <li><code>&lt;style&gt;@import "badge.css"&lt;/style&gt;</code> expanded in place</li>
          </ul>
          <span class="badge">HTTP 200 · gzip · @import</span>
        </div>
      </body></html>)HTML");
    srv.add_redirect("/legacy/theme.css", "/css/main.css", 302);
    srv.add_page("/css/main.css", "text/css; charset=utf-8", R"CSS(
        @import "palette.css";
        @import "print.css" print;
        @import "/css/extra.css";
        body { margin: 0; padding: 24px 32px; font: 16px/1.5 "DejaVu Sans", sans-serif; }
        h1 { color: var(--brand); font-size: 26px; margin: 0 0 8px; }
        .lede { color: #475569; margin: 0 0 16px; }
        .card { border-color: var(--brand); background-color: #ffffff; }
    )CSS");
    srv.add_page("/css/palette.css", "text/css; charset=utf-8", R"CSS(
        :root { --brand: #0f766e; }
        body { background-color: #f0fdfa; color: #134e4a; }
        .card { background-color: #fee2e2; width: 680px; padding: 16px 20px; border: 3px solid #dc2626; }
    )CSS");
    srv.add_page("/css/print.css", "text/css; charset=utf-8", ".card { border-width: 20px; }");
    srv.add_gzip_page("/css/extra.css", "text/css; charset=utf-8", R"CSS(
        code { font-family: "DejaVu Sans Mono", monospace; font-size: 13px; background: #ccfbf1; padding: 1px 4px; }
        li { margin-bottom: 4px; }
    )CSS");
    srv.add_page("/css/badge.css", "text/css; charset=utf-8", R"CSS(
        .badge { display: inline-block; padding: 4px 12px; margin-top: 8px;
                 background-color: #0f766e; color: #ffffff; font-size: 13px; font-weight: 700; }
    )CSS");
    if (!srv.start()) throw std::runtime_error("failed to bind loopback StaticSiteServer");

    toy::net::LoadOptions http_opts;
    http_opts.file_sandbox_root = "examples";
    toy::net::DocumentLoader http_loader{toy::net::ResourceLoader(http_opts)};
    auto http_page = http_loader.load(srv.url("/index.html"));
    report += "[HTTP] " + srv.url("/index.html") + "\n";
    for (const auto& line : http_page.log) report += "  " + line + "\n";
    if (!http_page.ok) throw std::runtime_error(http_page.error);
    report += "  " + render_loaded_page(http_page, 800, 600, "out/phase7-http-page.png") + "\n\n";

    // 2) Sandboxed file:// site + blocked escape attempt.
    const fs::path site = fs::path("out") / "phase7-site";
    fs::create_directories(site / "css");
    write_output("phase7-site/index.html",
                 "<!doctype html><html><head><link rel=\"stylesheet\" href=\"css/site.css\"></head>"
                 "<body><h1>file:// Sandbox</h1><div class=\"box\">Canonical path confined to "
                 "out/phase7-site; ../ escapes &amp; symlink escapes are rejected.</div></body></html>");
    write_output("phase7-site/css/site.css",
                 "@import \"theme.css\"; body { margin:24px; font:16px/1.5 sans-serif; }"
                 ".box { padding:16px; border:4px double #1d4ed8; background:#eff6ff; color:#1e3a8a; }");
    write_output("phase7-site/css/theme.css", "h1 { color:#1d4ed8; font-size:24px; margin:0 0 12px; }");

    toy::net::LoadOptions file_opts;
    file_opts.file_sandbox_root = site;
    file_opts.allow_http = false;
    toy::net::DocumentLoader file_loader{toy::net::ResourceLoader(file_opts)};
    const auto file_url = "file://" + fs::weakly_canonical(site / "index.html").string();
    auto file_page = file_loader.load(file_url);
    report += "[file://] " + file_url + " (sandbox root = " + site.string() + ")\n";
    for (const auto& line : file_page.log) report += "  " + line + "\n";
    if (!file_page.ok) throw std::runtime_error(file_page.error);
    report += "  " + render_loaded_page(file_page, 800, 300, "out/phase7-file-page.png") + "\n";

    auto blocked = file_loader.resources().fetch(file_url + "/../../../etc/hostname");
    report += "  escape attempt ../etc/hostname -> blocked: " + blocked.error + "\n";

    write_output("phase7-net-log.txt", report);
    return 0;
}


int demo_phase8() {
    namespace tb = toy::browser;
    std::string report = "=== Phase 8: JS VM + DOM Events + Interactive Tab ===\n\n";

    const fs::path app_path = fs::weakly_canonical(fs::path("examples") / "phase8-app.html");
    const std::string app_url = "file://" + app_path.string();

    tb::TabOptions topts;
    topts.viewport_width = 800;
    topts.viewport_height = 600;
    topts.load_options.file_sandbox_root = fs::current_path();
    tb::Tab tab(topts);

    auto eval_num = [&](std::string_view expr) -> std::string {
        auto r = tab.eval(expr);
        if (!r.ok) return "ERR(" + r.error + ")";
        if (r.value.is_string()) return r.value.u.string->utf8;
        toy::js::Completion c;
        return tab.vm()->to_utf8(r.value, c);
    };
    auto snap = [&](const std::string& name) {
        auto bmp = tab.render(false);
        std::string line = save_png(bmp, "out/" + name);
        report += "  " + line + "\n";
        std::cout << line << "\n";
    };

    // Frame 0: initial load (external CSS + external JS + inline bootstrap).
    if (!tab.navigate(app_url)) throw std::runtime_error("failed to load " + app_url);
    report += "[Frame 0] navigate -> " + tab.url() + "\n  title: " + tab.title() +
              ", count=" + eval_num("state.count") +
              ", readyState=" + eval_num("document.readyState") + "\n";
    snap("phase8-frame0.png");

    // Frame 1: hit-test clicks (counter delegation, todo submit/toggle, dark theme).
    tab.click_selector("#inc");
    tab.click_selector("#inc");
    tab.click_selector("#inc");
    tab.click_selector("#inc5");
    auto* input = tab.document();
    bool valid = false;
    auto input_id = toy::style::query_selector(*input, input->root(), "#todo-input", &valid);
    tab.set_input_value(input_id, "Verify back() keeps JS heap");
    tab.click_selector("#add-todo");
    tab.click_selector("#todos li[data-id='1']");  // rebuilds list + stats text (real layout change)
    (void)tab.render(false);

    const uint64_t layouts_before_paint = tab.stats().layout_builds;
    const uint64_t skipped_before_paint = tab.stats().skipped_layouts;
    (void)tab.eval("document.getElementById('count').style.color = '#dc2626'");  // pure color diff
    (void)tab.render(false);
    const uint64_t paint_relayouts = tab.stats().layout_builds - layouts_before_paint;
    const uint64_t paint_skipped = tab.stats().skipped_layouts - skipped_before_paint;

    const uint64_t layouts_before_theme = tab.stats().layout_builds;
    tab.click_selector("#theme-btn");  // colors + button label width change (real geometry change)
    (void)tab.render(false);
    const uint64_t theme_relayouts = tab.stats().layout_builds - layouts_before_theme;

    report += "\n[Frame 1] hit-test clicks:\n"
              "  count = " + eval_num("state.count") +
              ", todos = " + eval_num("state.todos.size") +
              ", stats = " + eval_num("document.getElementById('todo-stats').textContent") + "\n"
              "  dark theme = " + eval_num("document.body.classList.contains('dark')") +
              "\n  paint-only #count color change: relayouts=" + std::to_string(paint_relayouts) +
              " (skipped layouts +" + std::to_string(paint_skipped) + " via exact geometry diff)\n"
              "  theme + button label width change: relayouts=" + std::to_string(theme_relayouts) +
              " (geometry genuinely changed)\n";
    snap("phase8-frame1-click.png");

    // Frame 2: async/await + virtual timers (no wall-clock sleep).
    tab.click_selector("#fetch-btn");
    report += "\n[Frame 2] fetch clicked -> status immediately: " +
              eval_num("document.getElementById('fetch-status').textContent") + "\n";
    tab.advance_time(80.0);
    report += "  after +80ms virtual: " +
              eval_num("document.getElementById('fetch-status').textContent") + "\n";
    tab.advance_time(100.0);
    report += "  after +180ms virtual: " +
              eval_num("document.getElementById('fetch-status').textContent") +
              ", commits rendered = " + eval_num("document.querySelectorAll('#commits li').length") + "\n";
    snap("phase8-frame2-async.png");

    // History navigation: <a href> -> page 2 (new realm), back() -> page 1 (preserved realm).
    const bool nav2 = tab.click_selector("#next-link");
    const std::string page2_title = tab.title();
    const std::string realm2 = eval_num("typeof state");
    const bool went_back = tab.back();
    report += "\n[History] click <a href>: nav=" + std::to_string(nav2) + ", title=\"" + page2_title +
              "\", typeof state on page 2 = " + realm2 + "\n";
    report += "  back(): ok=" + std::to_string(went_back) + ", title=\"" + tab.title() +
              "\", preserved count = " + eval_num("state.count") +
              ", preserved todos = " + eval_num("state.todos.size") +
              ", dark still on = " + eval_num("document.body.classList.contains('dark')") + "\n";
    const bool went_fwd = tab.forward();
    report += "  forward(): ok=" + std::to_string(went_fwd) + ", title=\"" + tab.title() + "\"\n";
    tab.back();

    const auto& st = tab.stats();
    report += "\n[Pipeline stats]\n"
              "  style builds:        " + std::to_string(st.style_builds) + "\n"
              "  layout builds:       " + std::to_string(st.layout_builds) + "\n"
              "  skipped layouts:     " + std::to_string(st.skipped_layouts) + "\n"
              "  display list builds: " + std::to_string(st.display_list_builds) + "\n"
              "  rasterizations:      " + std::to_string(st.rasterizations) + "\n"
              "  DOM mutations:       " + std::to_string(st.mutations) + "\n"
              "  scripts executed:    " + std::to_string(st.scripts_executed) + "\n";

    report += "\n[Console]\n";
    for (const auto& line : tab.console_log()) report += "  " + line + "\n";
    report += "\n[Errors] " + std::to_string(tab.page_errors().size()) + "\n";
    for (const auto& line : tab.page_errors()) report += "  " + line + "\n";

    write_output("phase8-tab-log.txt", report);
    std::cout << report << "\n";
    return tab.page_errors().empty() ? 0 : 1;
}

int run_demo(int phase) {
    switch (phase) {
        case 1: return demo_phase1();
        case 2: return demo_phase2();
        case 3: return demo_phase3();
        case 4: return demo_phase4();
        case 5: return demo_phase5();
        case 6: return demo_phase6();
        case 7: return demo_phase7();
        case 8: return demo_phase8();
        default:
            std::cerr << "Phase " << phase << " demo is not implemented yet.\n";
            return 2;
    }
}

void print_usage() {
    std::cout << "toy-browser <command>\n"
                 "  demo <1..8>          Run a single phase demo into out/\n"
                 "  demo-all             Run every implemented phase demo\n"
                 "  inspect-dom <file>   Parse HTML and print the DOM tree\n"
                 "  inspect-css <file>   Parse CSS and print the CSSOM with specificity\n"
                 "  inspect-style <file> Parse HTML+CSS and print the computed Style Tree\n"
                 "  inspect-layout <file> Parse HTML+CSS and print laid-out boxes (x, y, w, h)\n"
                 "  inspect-paint <file>  Print the Appendix E Display List\n"
                 "  render <file> [out.png] [--width=N] [--height=N] [--full]  Render PNG via TTF\n"
                 "  fetch <url> [--ca-file=PEM] [--timeout-ms=N] [--root=DIR]\n"
                 "                       Fetch https:// (verified TLS), http:// or sandboxed file://\n"
                 "  render-url <url|file> [out.png] [--root=DIR] [--width=N] [--height=N]\n"
                 "                       [--ca-file=PEM] [--timeout-ms=N] [--click=CSS]...\n"
                 "                       [--advance=MS] [--no-js] [--full]  Render live Tab\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }
    const std::string cmd = argv[1];
    try {
        if (cmd == "demo" && argc >= 3) {
            return run_demo(std::stoi(argv[2]));
        }
        if (cmd == "demo-all") {
            for (int p = 1; p <= 8; ++p) {
                if (int rc = run_demo(p); rc != 0) return rc;
            }
            return 0;
        }
        if (cmd == "inspect-dom" && argc >= 3) {
            const std::string source = read_file(argv[2]);
            toy::html::TreeBuilder builder(source);
            toy::dom::Document doc = builder.parse();
            std::cout << doc.to_debug_tree();
            const std::string err = doc.validate();
            if (!err.empty()) std::cerr << "DOM VALIDATION ERROR: " << err << "\n";
            if (std::string_view(argv[1]) == "inspect-dom" && argc >= 4 &&
                std::string_view(argv[3]) == "--html") {
                std::cout << "\n--- serialized ---\n" << doc.serialize_html(doc.root()) << "\n";
            }
            return 0;
        }
        if (cmd == "inspect-css" && argc >= 3) {
            auto sheet = toy::css::parse_css(read_file(argv[2]), argv[2]);
            std::cout << toy::css::stylesheet_to_debug_string(sheet);
            return 0;
        }
        if (cmd == "inspect-style" && argc >= 3) {
            auto doc = toy::html::TreeBuilder(read_file(argv[2])).parse();
            toy::style::StyleContext ctx;
            ctx.viewport_width = 960;
            ctx.viewport_height = 640;
            auto styles = toy::style::build_style_tree(doc, {}, ctx);
            std::cout << styles.to_debug_tree();
            return 0;
        }
        if ((cmd == "inspect-layout" || cmd == "inspect-paint" || cmd == "render") && argc >= 3) {
            int vw = 960, vh = 800;
            bool full_page = false, builtin_font = false;
            std::string out_path = "out/render.png";
            for (int i = 3; i < argc; ++i) {
                const std::string a = argv[i];
                if (a.rfind("--width=", 0) == 0) vw = std::stoi(a.substr(8));
                else if (a.rfind("--height=", 0) == 0) vh = std::stoi(a.substr(9));
                else if (a == "--full") full_page = true;
                else if (a == "--builtin-font") builtin_font = true;
                else if (!a.empty() && a[0] != '-') out_path = a;
            }
            auto doc = toy::html::TreeBuilder(read_file(argv[2])).parse();
            toy::style::StyleContext ctx;
            ctx.viewport_width = vw;
            ctx.viewport_height = vh;
            auto styles = toy::style::build_style_tree(doc, {}, ctx);
            auto fonts = std::make_shared<toy::paint::FontManager>();
            std::unique_ptr<toy::layout::TextMeasurer> measurer;
            if (builtin_font) measurer = std::make_unique<toy::layout::BuiltinTextMeasurer>();
            else measurer = std::make_unique<toy::paint::TrueTypeTextMeasurer>(fonts);
            toy::layout::LayoutOptions lopts;
            lopts.viewport_width = vw;
            lopts.viewport_height = vh;
            auto layout = toy::layout::build_and_layout(styles, *measurer, lopts);
            if (cmd == "inspect-layout") {
                std::cout << layout.to_debug_tree();
                return 0;
            }
            const int out_h = full_page
                                  ? std::max(vh, static_cast<int>(std::ceil(layout.document_height())))
                                  : vh;
            if (cmd == "inspect-paint") {
                std::cout << toy::paint::build_display_list(layout, vw, out_h).to_debug_string();
                return 0;
            }
            toy::paint::GlyphCache cache;
            auto bmp = toy::paint::render_page(layout, vw, out_h, *fonts, {}, &cache);
            std::cout << save_png(bmp, out_path) << "\n";
            return 0;
        }
        if ((cmd == "fetch" || cmd == "render-url") && argc >= 3) {
            toy::net::LoadOptions nopts;
            nopts.file_sandbox_root = fs::current_path();
            int vw = 960, vh = 800;
            bool run_js = true, full_page = false;
            double advance_ms = 0.0;
            std::vector<std::string> clicks;
            std::string out_path = "out/url-render.png";
            for (int i = 3; i < argc; ++i) {
                const std::string a = argv[i];
                if (a.rfind("--root=", 0) == 0) nopts.file_sandbox_root = a.substr(7);
                else if (a.rfind("--ca-file=", 0) == 0) nopts.ca_file = a.substr(10);
                else if (a.rfind("--timeout-ms=", 0) == 0) nopts.total_timeout_ms = static_cast<uint32_t>(std::stoul(a.substr(13)));
                else if (a.rfind("--connect-timeout-ms=", 0) == 0) nopts.connect_timeout_ms = static_cast<uint32_t>(std::stoul(a.substr(21)));
                else if (a.rfind("--width=", 0) == 0) vw = std::stoi(a.substr(8));
                else if (a.rfind("--height=", 0) == 0) vh = std::stoi(a.substr(9));
                else if (a.rfind("--advance=", 0) == 0) advance_ms = std::stod(a.substr(10));
                else if (a.rfind("--click=", 0) == 0) clicks.push_back(a.substr(8));
                else if (a == "--no-js") run_js = false;
                else if (a == "--full") full_page = true;
                else if (!a.empty() && a[0] != '-') out_path = a;
            }
            std::string target = argv[2];
            auto url = toy::net::parse_url(target);
            if (!url && target.find("://") == std::string::npos && target != "about:blank") {
                target = "file://" + fs::weakly_canonical(fs::path(target)).string();
                url = toy::net::parse_url(target);
            }
            if (!url && target != "about:blank") {
                std::cerr << "error: invalid or unsupported URL\n";
                return 1;
            }
            if (cmd == "fetch") {
                auto res = toy::net::ResourceLoader(nopts).fetch(*url);
                std::cout << "status: " << res.status << " " << res.status_text << "\n";
                std::cout << "final-url: " << res.final_url.serialize() << "\n";
                for (const auto& r : res.redirect_chain) std::cout << "redirect: " << r.serialize() << "\n";
                if (!res.tls_handshakes.empty()) {
                    std::cout << "tls-library: " << toy::net::runtime_openssl_version() << "\n";
                    for (const auto& t : res.tls_handshakes) std::cout << "tls: " << t.summary() << "\n";
                }
                for (const auto& [k, v] : res.headers) std::cout << k << ": " << v << "\n";
                if (!res.error.empty()) std::cerr << "error: " << res.error << "\n";
                std::cout << "\n" << res.body_text() << "\n";
                return res.ok ? 0 : 1;
            }
            toy::browser::TabOptions topts;
            topts.viewport_width = vw;
            topts.viewport_height = vh;
            topts.load_options = nopts;
            topts.execute_scripts = run_js;
            toy::browser::Tab tab(topts);
            if (!tab.navigate(target)) {
                for (const auto& e : tab.page_errors()) std::cerr << "error: " << e << "\n";
                return 1;
            }
            for (const auto& line : tab.load_log()) std::cout << line << "\n";
            for (const auto& sel : clicks) {
                const bool hit = tab.click_selector(sel);
                std::cout << "click " << sel << " -> " << (hit ? "hit" : "not clickable")
                          << " (url: " << tab.url() << ")\n";
            }
            if (advance_ms > 0.0) tab.advance_time(advance_ms);
            for (const auto& line : tab.console_log()) std::cout << "console " << line << "\n";
            auto bmp = tab.render(full_page);
            std::cout << save_png(bmp, out_path) << " (title: " << tab.title() << ")\n";
            return 0;
        }
        print_usage();
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}

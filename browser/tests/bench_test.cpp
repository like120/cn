// Phase 10.2 — Regression tests for RuleSet/Bloom bucketing, PropertyTable linear<->indexed
// transitions, PNG ring-window deflate roundtrips, in-place LCA subtree restyle & fallbacks,
// pipeline telemetry, GC worklist reuse, and benchmark determinism.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "test_framework.hpp"
#include "toy/browser/bench.hpp"
#include "toy/browser/tab.hpp"
#include "toy/paint/canvas.hpp"
#include "toy/css/parser.hpp"
#include "toy/html/parser.hpp"
#include "toy/js/value.hpp"
#include "toy/js/vm.hpp"
#include "toy/paint/png.hpp"
#include "toy/style/matcher.hpp"
#include "toy/style/style_tree.hpp"

namespace {

std::shared_ptr<toy::paint::FontManager>& shared_test_fonts() {
    static auto fonts = std::make_shared<toy::paint::FontManager>();
    return fonts;
}

toy::browser::Tab make_tab(int w = 800, int h = 600) {
    toy::browser::TabOptions opts;
    opts.viewport_width = w;
    opts.viewport_height = h;
    opts.shared_fonts = shared_test_fonts();
    return toy::browser::Tab(std::move(opts));
}

std::string js_str(toy::browser::Tab& tab, std::string_view code) {
    auto r = tab.eval(code);
    if (!r.ok) return "EVAL_ERROR: " + r.error;
    if (r.value.is_string()) return r.value.u.string->utf8;
    if (r.value.is_number()) return toy::js::number_to_string(r.value.u.number);
    if (r.value.is_bool()) return r.value.u.boolean ? "true" : "false";
    return "<other>";
}

uint64_t tab_layout_hash(toy::browser::Tab& tab) {
    const auto* lt = tab.layout();
    return lt ? toy::browser::layout_geometry_hash(*lt) : 0;
}

std::string describe_box(const toy::layout::LayoutBox& b) {
    std::ostringstream os;
    os << "type=" << int(b.type) << " parent=" << b.parent << " tag=" << b.tag
       << " rect=(" << b.border_box.x << "," << b.border_box.y << "," << b.border_box.width
       << "," << b.border_box.height << ") text=" << std::quoted(b.text);
    return os.str();
}

void check_same_layout(toy::browser::Tab& a, toy::browser::Tab& b) {
    const auto* la = a.layout();
    const auto* lb = b.layout();
    REQUIRE(la != nullptr);
    REQUIRE(lb != nullptr);
    if (la->boxes().size() != lb->boxes().size()) {
        std::cerr << "  box count differs: " << la->boxes().size() << " vs " << lb->boxes().size()
                  << "\n";
    }
    const size_t n = std::min(la->boxes().size(), lb->boxes().size());
    for (size_t i = 0; i < n; ++i) {
        if (describe_box(la->boxes()[i]) != describe_box(lb->boxes()[i])) {
            std::cerr << "  first box diff at #" << i << ":\n    A: "
                      << describe_box(la->boxes()[i]) << "\n    B: "
                      << describe_box(lb->boxes()[i]) << "\n";
            break;
        }
    }
    CHECK_EQ(toy::browser::layout_geometry_hash(*la), toy::browser::layout_geometry_hash(*lb));
}

}  // namespace

TEST_CASE("bench: deterministic output & stage telemetry on small and medium pages") {
    for (auto scale : {toy::browser::BenchScale::kSmall, toy::browser::BenchScale::kMedium}) {
        auto page = toy::browser::generate_bench_page(scale);
        auto a = toy::browser::run_bench_once(page.html, 640, 900);
        auto b = toy::browser::run_bench_once(page.html, 640, 900);
        CHECK(a.js_ok);
        CHECK(b.js_ok);
        CHECK(a.png_bytes > 1000);
        CHECK_EQ(a.pixel_crc32, b.pixel_crc32);
        CHECK_EQ(a.layout_hash, b.layout_hash);
        CHECK(a.profile.dom_elements > 100);
        CHECK(a.profile.css_rules > 10);
        CHECK(a.profile.style_nodes > 100);
        CHECK(a.profile.layout_boxes > 100);
        CHECK(a.profile.display_items > 50);
        CHECK(a.profile.rules_matched > 0);
        CHECK(a.profile.rules_tested >= a.profile.rules_matched);
        CHECK(a.profile.cascade_records > a.profile.dom_elements);  // counted without cascade_log
        CHECK(a.profile.style_compute_ms > 0.0);
        CHECK(a.profile.png_encode_ms > 0.0);
        // Sub-timers are nested inside their parent stage (never double-counted).
        CHECK(a.profile.selector_match_ms <= a.profile.style_compute_ms + 0.5);
        CHECK(a.profile.deflate_ms <= a.profile.png_encode_ms + 0.5);
        CHECK(a.profile.png_filter_ms <= a.profile.png_encode_ms + 0.5);
        CHECK(a.profile.total_ms() <= a.wall_ms + 10.0);
    }
}

TEST_CASE("bench: incremental color updates skip relayout; no-op writes skip restyle") {
    auto page = toy::browser::generate_bench_page(toy::browser::BenchScale::kSmall);
    auto inc = toy::browser::run_incremental_color_bench(page.name, page.html, 640, 900);
    CHECK_EQ(inc.relayouts_on_color, 0u);
    CHECK_EQ(inc.skipped_layouts_on_color, 1u);
    CHECK_EQ(inc.incremental_restyles_on_color, 1u);
    CHECK_EQ(inc.single_relayouts, 0u);
    CHECK_EQ(inc.single_incremental_restyles, 1u);
    CHECK_EQ(inc.noop_style_builds, 0u);
}

TEST_CASE("style: RuleSet + Bloom128 candidate filtering matches brute-force under mutations") {
    using namespace toy;
    auto doc = html::TreeBuilder(R"HTML(<!doctype html><html><body>
        <div id="a" class="x wrap" data-k="1">
            <section class="mid">
                <p id="y" class="a b">one <em class="deep">em1</em></p>
                <p class="skip">two</p>
                <ul>
                    <li class="sib">l1</li>
                    <li>l2</li>
                    <li class="a">l3</li>
                    <li>l4</li>
                </ul>
            </section>
            <div id="b" class="x"><span>sp</span></div>
        </div>
        <a id="lnk" href="#x">link</a>
    </body></html>)HTML").parse();

    auto sheet = css::CssParser(R"CSS(
        #a { color: red; }
        #a#b { color: blue; }
        .a.b { color: green; }
        :is(.x, #y) > p { margin: 3px; }
        :where(section, div) span { color: purple; }
        :not(.skip) + li { padding: 2px; }
        .sib ~ li { border-top-width: 1px; }
        [data-k] { min-width: 10px; }
        div > p em { font-style: normal; }
        #deep .mid em { font-weight: 700; }
        a:hover { color: orange; }
        [style] { visibility: hidden; }
        #a.a { color: teal; }
        .dup.dup { color: navy; }
        li:nth-child(2n+1) { line-height: 2; }
        :root { font-size: 17px; }
        .wrap .x, #y em { text-align: right; }
        div :is(.mid, .other) :not(.skip) { color: olive; }
        [data-k="1"] .deep { color: silver; }
        [data-k="2"] .deep { color: maroon; }
        [DATA-K="1" i] span { color: fuchsia; }
        [class~="b"] > em.deep { color: aqua; }
        section.mid > p#y.a.b { padding-left: 7px; }
        p.a.b.missing { padding-left: 9px; }
        li.a[data-rank="7"] { color: lime; }
        li.a[data-rank="8"] { color: black; }
    )CSS").parse_stylesheet();
    auto refs = css::collect_active_rules(sheet, 0, 800, 600);
    style::RuleSet rs(refs);
    style::DynamicState dyn;
    dyn.hovered = style::query_selector(doc, doc.root(), "#lnk");

    // Exact multiset equality (not just superset): catches both false negatives (missed
    // bucket/bloom key) and duplicate visits (same element matching multiple buckets).
    auto verify = [&]() {
        size_t total_want = 0;
        for (dom::NodeId id : doc.descendants(doc.root(), true)) {
            if (!doc.as_element(id)) continue;
            std::multiset<const css::ComplexSelector*> got, want;
            rs.for_each_candidate(doc, id, [&](const style::BucketedSelector& bs) {
                if (style::matches_selector(doc, id, *bs.selector, dyn)) got.insert(bs.selector);
            });
            for (const auto& ref : refs) {
                for (const auto& sel : ref.rule->selectors) {
                    if (style::matches_selector(doc, id, sel, dyn)) want.insert(&sel);
                }
            }
            total_want += want.size();
            CHECK(got == want);
        }
        CHECK(total_want > 15);  // sanity: the stylesheet actually matches plenty of nodes
    };

    verify();
    // Attribute mutations must keep ElementData id/class caches in sync with matching.
    const dom::NodeId a = style::query_selector(doc, doc.root(), "#a");
    const dom::NodeId b = style::query_selector(doc, doc.root(), "#b");
    const dom::NodeId li3 = style::query_selector(doc, doc.root(), "li.a");
    doc.set_attribute(b, "id", "a");
    doc.set_attribute(b, "class", "a dup");
    doc.remove_attribute(a, "data-k");
    doc.set_attribute(li3, "style", "color: pink");
    doc.set_attribute(li3, "class", "  sib   dup   dup  ");
    verify();
    doc.remove_attribute(b, "id");
    doc.remove_attribute(li3, "style");
    doc.remove_attribute(li3, "class");
    verify();
    doc.set_attribute(a, "data-k", "2");
    doc.set_attribute(li3, "data-rank", "8");
    verify();
    doc.set_attribute(a, "data-k", "1");
    doc.set_attribute(li3, "data-rank", "7");
    verify();
}

TEST_CASE("style: CoW custom properties & declared-mask defaults match cascade semantics") {
    using namespace toy;
    auto doc = html::TreeBuilder(R"HTML(<!doctype html><html><body>
        <div id="p" class="ob">
            <span id="c1">auto-inherit</span>
            <span id="c2" class="exp">explicit-inherit</span>
            <span id="ov" class="override">override</span>
            <span id="cyc" class="cyc">cyclic</span>
            <span id="inh" class="inh">inh</span>
            <span id="uns" class="uns">uns</span>
            <span id="rev" class="rev">rev</span>
        </div>
        <div id="b">border</div>
    </body></html>)HTML").parse();
    // Inject author stylesheet via <style> in <head>.
    const dom::NodeId html_el = style::query_selector(doc, doc.root(), "html");
    const dom::NodeId head = doc.first_child(html_el);
    const dom::NodeId st = doc.create_element("style");
    doc.append_child(st, doc.create_text(R"CSS(
        :root { --x: 10px; --c: red; }
        .ob { font-style: oblique; }
        .exp { font-style: inherit; }
        .override { --x: 20px; width: var(--x); }
        .cyc { --x: var(--x); width: var(--x, 33px); }
        .inh { --x: inherit; width: var(--x); }
        .uns { --x: unset; width: var(--x); }
        .rev { --x: revert; width: var(--x, 44px); }
        #b { color: rgb(9, 8, 7); border-top-style: solid; border-right-width: 5px; }
    )CSS"));
    doc.append_child(head, st);
    style::StyleTree tree = style::build_style_tree(doc, {});
    auto cs = [&](std::string_view sel) -> const style::ComputedStyle& {
        const dom::NodeId el = style::query_selector(doc, doc.root(), sel);
        REQUIRE(el != dom::kNullNode);
        return tree[tree.style_node_for(el)].style;
    };
    const auto& root_s = cs("html");
    const auto& p = cs("#p");
    const auto& c1 = cs("#c1");
    const auto& c2 = cs("#c2");
    // Zero-copy inheritance & CoW pointer sharing on elements without `--*` winners.
    CHECK(c1.font_style == style::FontStyle::kOblique);
    CHECK(c2.font_style == style::FontStyle::kOblique);  // explicit inherit now agrees
    CHECK(p.custom_properties.get() == root_s.custom_properties.get());
    CHECK(c1.custom_properties.get() == p.custom_properties.get());
    CHECK_EQ(css::value_to_string(c1.custom_props().at("--x")), "10px");

    const auto& ov = cs("#ov");
    CHECK(ov.custom_properties.get() != p.custom_properties.get());
    CHECK_EQ(css::value_to_string(ov.custom_props().at("--x")), "20px");
    CHECK_EQ(css::value_to_string(ov.custom_props().at("--c")), "red");  // inherited alongside override
    CHECK_EQ(ov.width.value, 20.0);
    CHECK_EQ(css::value_to_string(p.custom_props().at("--x")), "10px");  // parent untouched

    CHECK_EQ(css::value_to_string(cs("#cyc").custom_props().at("--x")), "__guaranteed_invalid__");
    // Engine's documented simplification (substitute_vars): guaranteed-invalid propagates
    // IACVT -> `unset` -> initial `width: auto` (fallback not consulted).
    CHECK(cs("#cyc").width.is_auto());
    CHECK_EQ(cs("#inh").width.value, 10.0);
    CHECK_EQ(cs("#uns").width.value, 10.0);
    CHECK(!cs("#rev").custom_props().count("--x"));
    CHECK_EQ(cs("#rev").width.value, 44.0);

    // Declared-mask border rules: active style + undeclared width -> medium (3px);
    // declared width + undeclared style (none) -> 0px; undeclared color -> currentcolor.
    const auto& b = cs("#b");
    CHECK_EQ(b.border_width.top, 3.0);
    CHECK_EQ(b.border_width.right, 0.0);
    CHECK((b.border_color.top == css::Color{9, 8, 7, 255}));
    CHECK((b.border_color.left == css::Color{9, 8, 7, 255}));

    // Root without font-size declaration honors StyleContext::initial_font_size.
    style::StyleContext ctx20;
    ctx20.initial_font_size = 20.0;
    auto doc2 = html::TreeBuilder("<html><body><p id='t'>x</p></body></html>").parse();
    style::StyleTree t2 = style::build_style_tree(doc2, {}, ctx20);
    const dom::NodeId p2 = style::query_selector(doc2, doc2.root(), "#t");
    CHECK_EQ(t2[t2.root()].style.font_size, 20.0);
    CHECK_EQ(t2[t2.style_node_for(p2)].style.font_size, 20.0);
}

TEST_CASE("js: PropertyTable linear (<=8) <-> indexed (>8) transitions preserve order & attrs") {
    using namespace toy::js;
    PropertyTable t;
    CHECK_EQ(t.size(), size_t{0});
    CHECK(t.find("missing") == nullptr);

    // Linear phase: 1..8 string properties.
    for (int i = 0; i < 8; ++i) {
        std::string k = std::string("k") + std::to_string(i);
        t.set(k, Property{Value(double(i)), nullptr, nullptr, kDefaultAttrs});
        CHECK_EQ(t.size(), size_t(i + 1));
    }
    for (int i = 0; i < 8; ++i) {
        const auto* p = t.find(std::string("k") + std::to_string(i));
        CHECK(p != nullptr);
        CHECK_EQ(p->value.u.number, double(i));
    }
    // Overwrite in linear mode must not change size or position.
    t.set("k3", Property{Value(99.0), nullptr, nullptr, kDefaultAttrs & ~kEnumerable});
    CHECK_EQ(t.size(), size_t{8});
    CHECK_EQ(t.find("k3")->value.u.number, 99.0);
    CHECK(!t.find("k3")->enumerable());

    // 9th property materializes the hash index.
    t.set("k8", Property{Value(8.0)});
    CHECK_EQ(t.size(), size_t{9});
    for (int i = 0; i < 9; ++i) {
        CHECK(t.find(std::string("k") + std::to_string(i)) != nullptr);
    }
    CHECK(t.find("nope") == nullptr);
    // ES own_keys: integer indices ascending first, then strings in insertion order.
    t.set("10", Property{Value(10.0)});
    t.set("2", Property{Value(2.0)});
    CHECK_EQ(t.size(), size_t{11});
    const std::vector<std::string> want_all = {
        "2", "10", "k0", "k1", "k2", "k3", "k4", "k5", "k6", "k7", "k8"};
    CHECK(t.own_keys(false) == want_all);
    std::vector<std::string> want_enum = want_all;
    want_enum.erase(std::find(want_enum.begin(), want_enum.end(), "k3"));
    CHECK(t.own_keys(true) == want_enum);

    // Overwrite in indexed mode + hetero string_view lookup on temporary-free path.
    t.set("k0", Property{Value(-1.0)});
    CHECK_EQ(t.size(), size_t{11});
    CHECK_EQ(t.find(std::string_view("k0"))->value.u.number, -1.0);
    CHECK(t.own_keys(false) == want_all);

    // Erase down through indexed -> linear threshold (size <= 4 drops index).
    CHECK(!t.erase("absent"));
    CHECK(t.erase("k5"));
    CHECK(t.erase("10"));
    CHECK(t.erase("k7"));
    CHECK(t.erase("k8"));
    CHECK(t.erase("2"));
    CHECK(t.erase("k1"));
    CHECK_EQ(t.size(), size_t{5});
    CHECK(t.find("k5") == nullptr);
    CHECK(t.find("k2") != nullptr);
    CHECK(t.erase("k6"));  // size 4 -> index dropped
    CHECK_EQ(t.size(), size_t{4});
    const std::vector<std::string> want_left = {"k0", "k2", "k3", "k4"};
    CHECK(t.own_keys(false) == want_left);
    t.set("new", Property{Value(7.0)});  // insert after index drop (back to linear)
    CHECK_EQ(t.size(), size_t{5});
    CHECK_EQ(t.find("new")->value.u.number, 7.0);
    t.clear();
    CHECK_EQ(t.size(), size_t{0});
    CHECK(t.find("k0") == nullptr);
    t.set("k0", Property{Value(42.0)});
    CHECK_EQ(t.size(), size_t{1});
    CHECK_EQ(t.find("k0")->value.u.number, 42.0);
}

TEST_CASE("png: adaptive filtering + 128 KiB ring LZ77 roundtrips bit-exact on edge patterns") {
    using namespace toy::paint;
    auto roundtrip = [](int w, int h, std::vector<uint8_t> px) {
        REQUIRE_EQ(px.size(), size_t(w) * size_t(h) * 4);
        auto png = encode_png_rgba8(w, h, px);
        auto dec = decode_png_rgba8(png);
        REQUIRE(dec.has_value());
        CHECK_EQ(dec->width, w);
        CHECK_EQ(dec->height, h);
        CHECK(dec->rgba8 == px);
        CHECK_EQ(crc32(dec->rgba8), crc32(px));
    };

    // 1. Solid color & vertical/horizontal gradients (exercises Sub/Up/Average/Paeth + long runs).
    {
        const int w = 517, h = 313;  // odd width, >128 KiB total (517*313*4 = 647 KiB)
        std::vector<uint8_t> px(size_t(w) * h * 4);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                size_t o = (size_t(y) * w + x) * 4;
                // Repeat a 40 KiB block every 100 KiB so matches land inside the 128 KiB
                // ring window AND wrap past the kWindow-262 guard at all alignments.
                size_t phase = (size_t(y) * w + x) % (100 * 1024 / 4);
                uint8_t v = (phase < 40 * 1024 / 4)
                                ? uint8_t((phase * 1315423911u) >> 13)
                                : uint8_t((x + y) & 0xff);
                px[o + 0] = v;
                px[o + 1] = uint8_t(v ^ 0x5a);
                px[o + 2] = uint8_t(y & 0xff);
                px[o + 3] = 255;
            }
        }
        roundtrip(w, h, std::move(px));
    }
    // 2. Single very wide row (> 128 KiB in ONE scanline, match spanning ring wraparound).
    {
        const int w = 40000, h = 2;  // 160 KiB/row
        std::vector<uint8_t> px(size_t(w) * h * 4);
        for (int x = 0; x < w; ++x) {
            size_t o = size_t(x) * 4;
            uint8_t v = uint8_t(((x % 33000) * 2654435761u) >> 19);
            px[o] = v; px[o + 1] = uint8_t(v * 3); px[o + 2] = 0x80; px[o + 3] = 0xff;
            px[size_t(w) * 4 + o] = px[o];  // row 1 identical to row 0
        }
        roundtrip(w, h, std::move(px));
    }
    // 3. Incompressible PRNG noise (stored-block / literal fallback) & degenerate shapes.
    {
        uint32_t s = 0x12345678u;
        const int w = 97, h = 61;
        std::vector<uint8_t> px(size_t(w) * h * 4);
        for (auto& b : px) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; b = uint8_t(s); }
        roundtrip(w, h, std::move(px));
        roundtrip(1, 1, {10, 20, 30, 40});
        roundtrip(1, 200, std::vector<uint8_t>(800, 0x77));
        roundtrip(300, 1, std::vector<uint8_t>(1200, 0x42));
    }
}

TEST_CASE("tab: render -> save_png decodes to identical pixel CRC32 as bench harness") {
    auto page = toy::browser::generate_bench_page(toy::browser::BenchScale::kSmall);
    auto ref = toy::browser::run_bench_once(page.html, 640, 900);
    auto tab = make_tab(640, 900);
    CHECK(tab.load_html(page.html));
    (void)tab.render(false);
    const std::string path = "out/test-phase10-2-roundtrip.png";
    CHECK_EQ(tab.save_png(path, false), std::string(""));
    // Read back & decode.
    auto dec = [&]() -> std::optional<toy::paint::DecodedPng> {
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return std::nullopt;
        std::vector<uint8_t> bytes;
        uint8_t buf[8192];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) bytes.insert(bytes.end(), buf, buf + n);
        std::fclose(f);
        return toy::paint::decode_png_rgba8(bytes);
    }();
    std::filesystem::remove(path);
    REQUIRE(dec.has_value());
    CHECK_EQ(toy::paint::crc32(dec->rgba8), ref.pixel_crc32);
}

namespace {

constexpr std::string_view kRestyleHtml = R"HTML(<!doctype html>
<html><head><style>
  #a { color: rgb(10, 20, 30); }
  #b { padding: 4px; }
  .item { font-size: 14px; }
</style></head>
<body>
  <div id="a">
    <div id="b"><span id="t" class="item">Hello</span></div>
  </div>
  <div id="c"><span id="u" class="item">Other</span></div>
</body></html>)HTML";

}  // namespace

TEST_CASE("tab: inline-style LCA in-place restyle is exact & handles every fallback") {
    using namespace toy;
    // 1. Single-node color-only: in-place restyle + zero relayout, pixels == fresh full build.
    {
        auto tab = make_tab();
        CHECK(tab.load_html(kRestyleHtml));
        const uint64_t h0 = tab_layout_hash(tab);
        const uint64_t lb0 = tab.stats().layout_builds;
        auto r = tab.eval("document.getElementById('t').style.color = 'rgb(200, 10, 30)';");
        CHECK(r.ok);
        (void)tab.render(false);
        CHECK_EQ(tab.stats().incremental_restyles, 1u);
        CHECK_EQ(tab.stats().layout_builds, lb0);
        CHECK_EQ(tab_layout_hash(tab), h0);
        auto bmp_inc = tab.render(false);

        auto fresh = make_tab();
        CHECK(fresh.load_html(R"HTML(<!doctype html><html><head><style>
          #a { color: rgb(10, 20, 30); } #b { padding: 4px; } .item { font-size: 14px; }
        </style></head><body><div id="a"><div id="b"><span id="t" class="item"
          style="color: rgb(200, 10, 30);">Hello</span></div></div>
          <div id="c"><span id="u" class="item">Other</span></div></body></html>)HTML"));
        auto bmp_full = fresh.render(false);
        CHECK(bmp_inc.to_straight_rgba() == bmp_full.to_straight_rgba());
    }

    // 2. Sibling LCAs (#b and #c -> LCA is <body>): one in-place restyle, zero relayout.
    {
        auto tab = make_tab();
        CHECK(tab.load_html(kRestyleHtml));
        const uint64_t lb0 = tab.stats().layout_builds;
        auto r = tab.eval("document.getElementById('t').style.color = 'red';"
                          "document.getElementById('u').style.setProperty('background-color', 'blue');");
        CHECK(r.ok);
        tab.ensure_layout();
        CHECK_EQ(tab.stats().incremental_restyles, 1u);
        CHECK_EQ(tab.stats().layout_builds, lb0);
        CHECK_EQ(js_str(tab, "getComputedStyle(document.getElementById('u')).backgroundColor"),
                 "rgb(0, 0, 255)");
    }

    // 3. Geometry-affecting inline change (padding on #b): in-place restyle + relayout,
    //    layout hash MUST equal a fresh full pipeline run.
    {
        auto tab = make_tab();
        CHECK(tab.load_html(kRestyleHtml));
        (void)tab_layout_hash(tab);
        CHECK(tab.eval("document.getElementById('b').style.padding = '23px';").ok);
        (void)tab_layout_hash(tab);
        CHECK_EQ(tab.stats().incremental_restyles, 1u);
        auto fresh = make_tab();
        CHECK(fresh.load_html(kRestyleHtml));
        CHECK(fresh.eval("document.getElementById('b').setAttribute('style', 'padding: 23px');").ok);
        // Force fresh full rebuild by also nudging a class attribute (disables inline-only path).
        fresh.document()->set_attribute(
            style::query_selector(*fresh.document(), fresh.document()->root(), "#c"), "data-z", "1");
        check_same_layout(tab, fresh);
    }

    // 4. Root display:none flip AND mid-walk descendant display flip: must fall back to
    //    full rebuild (no partial StyleTree reuse) and match fresh geometry.
    for (std::string_view script : {
             "document.getElementById('b').style.display = 'none';",
             "document.getElementById('a').style.padding = '7px';"
             "document.getElementById('t').style.display = 'none';",
             "document.getElementById('t').style.display = 'block';"
             "document.getElementById('t').style.width = '333px';"}) {
        auto tab = make_tab();
        CHECK(tab.load_html(kRestyleHtml));
        if (script.find("width") != std::string_view::npos) {
            CHECK(tab.eval("document.getElementById('t').style.display = 'none';").ok);
        }
        (void)tab_layout_hash(tab);
        const uint64_t ir0 = tab.stats().incremental_restyles;
        CHECK(tab.eval(script).ok);
        (void)tab_layout_hash(tab);
        CHECK_EQ(tab.stats().incremental_restyles, ir0);  // fell back to full rebuild
        auto fresh = make_tab();
        CHECK(fresh.load_html(kRestyleHtml));
        CHECK(fresh.eval(script).ok);
        fresh.document()->set_attribute(
            style::query_selector(*fresh.document(), fresh.document()->root(), "#c"), "data-z", "1");
        check_same_layout(tab, fresh);
    }

    // 5. [style] attribute selector anywhere in author CSS disables inline-only restyle.
    {
        auto tab = make_tab();
        CHECK(tab.load_html(R"HTML(<style>div[style] { border-top: 2px solid black; }</style><div id="x">Hi</div><div id="y">Yo</div>)HTML"));
        (void)tab_layout_hash(tab);
        const double h_before = tab.border_box_for(
            style::query_selector(*tab.document(), tab.document()->root(), "#y")).y;
        CHECK(tab.eval("document.getElementById('x').style.color = 'red';").ok);
        CHECK_EQ(tab.border_box_for(
                     style::query_selector(*tab.document(), tab.document()->root(), "#y")).y,
                 h_before + 2.0);
        CHECK_EQ(tab.stats().incremental_restyles, 0u);
    }

    // 6. Inherited color vs inherited font-size on LCA root (#a): color skips layout,
    //    font-size relayouts and matches full rebuild.
    {
        auto tab = make_tab();
        CHECK(tab.load_html(kRestyleHtml));
        const uint64_t lb0 = tab.stats().layout_builds;
        CHECK(tab.eval("document.getElementById('a').style.color = 'rgb(1, 2, 3)';").ok);
        tab.ensure_layout();
        CHECK_EQ(tab.stats().incremental_restyles, 1u);
        CHECK_EQ(tab.stats().layout_builds, lb0);
        CHECK_EQ(js_str(tab, "getComputedStyle(document.getElementById('t')).color"),
                 "rgb(1, 2, 3)");
        CHECK(tab.eval("document.getElementById('a').style.fontSize = '31px';").ok);
        (void)tab_layout_hash(tab);
        CHECK_EQ(tab.stats().layout_builds, lb0 + 1);
        auto fresh = make_tab();
        CHECK(fresh.load_html(kRestyleHtml));
        CHECK(fresh.eval("document.getElementById('a').style.cssText = "
                         "'color: rgb(1, 2, 3); font-size: 31px;';").ok);
        fresh.document()->set_attribute(
            style::query_selector(*fresh.document(), fresh.document()->root(), "#c"), "data-z", "1");
        check_same_layout(tab, fresh);
    }
}

TEST_CASE("tab: direct C++ DOM mutation after JS kStyle notification is never masked") {
    using namespace toy;
    auto tab = make_tab();
    CHECK(tab.load_html(R"HTML(<div id="x">X</div><div id="after">A</div>)HTML"));
    (void)tab_layout_hash(tab);
    // JS inline style write marks kStyle + inline_style_only and syncs last_notified_epoch.
    CHECK(tab.eval("document.getElementById('x').style.color = 'red';").ok);
    // Direct C++ DOM mutation bypasses DomBindings::notify_mutated entirely.
    auto& doc = *tab.document();
    const dom::NodeId body = style::query_selector(doc, doc.root(), "body");
    const dom::NodeId big = doc.create_element("div");
    doc.set_attribute(big, "style", "height: 250px;");
    const dom::NodeId txt = doc.create_text("inserted-from-cpp");
    doc.append_child(big, txt);
    doc.append_child(body, big);

    (void)tab_layout_hash(tab);
    CHECK_EQ(tab.stats().incremental_restyles, 0u);  // escalated to full kLayout rebuild
    const dom::NodeId big_again = style::query_selector(doc, doc.root(), "body > div:last-child");
    CHECK_NEAR(tab.border_box_for(big_again).height, 250.0, 1e-6);

    auto fresh = make_tab();
    CHECK(fresh.load_html(R"HTML(<div id="x" style="color: red;">X</div><div id="after">A</div><div style="height: 250px;">inserted-from-cpp</div>)HTML"));
    check_same_layout(tab, fresh);

    // Second variant: mouse_move raises kStyle, then direct C++ set_attribute changes geometry.
    const uint64_t lb1 = tab.stats().layout_builds;
    (void)tab.mouse_move(2.0, 2.0);
    doc.set_attribute(style::query_selector(doc, doc.root(), "#x"), "style", "height: 120px;");
    (void)tab_layout_hash(tab);
    CHECK(tab.stats().layout_builds > lb1);
}

TEST_CASE("tab: :hover { font-size } on bare text relayouts & restores on unhover") {
    using namespace toy;
    auto tab = make_tab();
    CHECK(tab.load_html(R"HTML(<style>#box:hover { font-size: 32px; color: red; }</style>
        <div id="box">bare text</div><div id="after">next</div>)HTML"));
    const dom::NodeId box = style::query_selector(*tab.document(), tab.document()->root(), "#box");
    const dom::NodeId after = style::query_selector(*tab.document(), tab.document()->root(), "#after");
    const auto b0 = tab.border_box_for(box);
    const double y0 = tab.border_box_for(after).y;
    const uint64_t lb0 = tab.stats().layout_builds;
    CHECK(b0.height > 0.0);
    (void)tab.mouse_move(b0.x + 2.0, b0.y + b0.height * 0.5);
    tab.ensure_layout();
    const double y1 = tab.border_box_for(after).y;
    CHECK(y1 > y0 + 10.0);
    CHECK(tab.stats().layout_builds > lb0);
    (void)tab.mouse_move(799.0, 599.0);
    tab.ensure_layout();
    CHECK_NEAR(tab.border_box_for(after).y, y0, 1e-6);
}

TEST_CASE("style: cascade_records telemetry == materialized cascade_log; restyle log never grows") {
    using namespace toy;
    auto page = browser::generate_bench_page(browser::BenchScale::kSmall);
    auto doc = html::TreeBuilder(page.html).parse();
    style::StyleContext ctx;
    ctx.viewport_width = 800;
    ctx.viewport_height = 600;
    ctx.record_cascade = true;
    profile::PipelineProfile prof;
    style::StyleTree tree(doc);
    {
        profile::ScopedSession session(prof);
        tree = style::build_style_tree(doc, {}, ctx);
    }
    uint64_t log_total = 0;
    for (const auto& [sid, recs] : tree.cascade_log) {
        (void)sid;
        log_total += recs.size();
    }
    CHECK(prof.cascade_records > 0);
    CHECK_EQ(prof.cascade_records, log_total);

    // In-place restyle twice on one element with record_cascade=true: entries replace, not append.
    const dom::NodeId target = style::query_selector(doc, doc.root(), ".price");
    REQUIRE(target != dom::kNullNode);
    auto author = style::assemble_author_styles(doc, {}, ctx);
    const style::StyleNodeId sid = tree.style_node_for(target);
    const size_t before = tree.cascade_log[sid].size();
    for (int i = 0; i < 2; ++i) {
        doc.set_attribute(target, "style", "color: rgb(9, 8, 7);");
        bool geom = true;
        CHECK(style::restyle_subtree_in_place(tree, target, *author, ctx, &geom));
        CHECK(!geom);
    }
    CHECK(tree.cascade_log[sid].size() > 0);
    CHECK_EQ(tree.cascade_log[sid].size(), before);
    // CascadeRecord stream for `sid` must equal a clean full rebuild's stream.
    style::StyleTree full = style::build_style_tree(doc, {}, ctx);
    const auto& a = tree.cascade_log[sid];
    const auto& b = full.cascade_log[sid];
    REQUIRE_EQ(a.size(), b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        CHECK(a[i].property == b[i].property);
        CHECK_EQ(a[i].origin_rank, b[i].origin_rank);
        CHECK(a[i].specificity == b[i].specificity);
        CHECK_EQ(a[i].inline_style, b[i].inline_style);
        CHECK_EQ(a[i].source_order, b[i].source_order);
    }
}

TEST_CASE("js: reused GC mark worklist preserves live graph across alternating heap sizes") {
    using namespace toy::js;
    VmLimits limits;
    limits.max_steps = 200'000'000;
    limits.gc_threshold_bytes = 512u * 1024u * 1024u;  // manual GC only
    Vm vm(limits);
    CHECK(vm.execute("globalThis.keep = [];", "<init>").ok);
    for (int round = 0; round < 3; ++round) {
        const int n = (round == 1) ? 50 : 30000;  // large -> tiny (reuses capacity) -> large
        auto r = vm.execute(
            std::string("keep.length = 0; for (let i = 0; i < ") + std::to_string(n) +
            "; i++) keep.push({ id: i, s: 'v' + (i % 7), next: i > 0 ? keep[i - 1] : null });"
            "for (let j = 0; j < 20000; j++) ({ junk: j, arr: [j] });",
            "<alloc>");
        CHECK(r.ok);
        vm.collect_garbage();
        auto chk = vm.execute(
            std::string("keep.length === ") + std::to_string(n) +
            " && keep[keep.length - 1].id === keep.length - 1"
            " && keep[keep.length - 1].next.next.s === 'v' + ((keep.length - 3) % 7)",
            "<verify>");
        CHECK(chk.ok);
        CHECK(chk.value.is_bool());
        CHECK(chk.value.u.boolean);
    }
    CHECK(vm.gc_cycles() >= 3u);
}

TEST_CASE("png: chunked early-exit & row-equal fast path match brute-force filter oracle") {
    using namespace toy::paint;
    auto extract_idat = [](const std::vector<uint8_t>& png) {
        std::vector<uint8_t> idat;
        REQUIRE(png.size() > 8);
        size_t pos = 8;
        while (pos + 12 <= png.size()) {
            auto be32 = [&](size_t o) {
                return (uint32_t(png[o]) << 24) | (uint32_t(png[o + 1]) << 16) |
                       (uint32_t(png[o + 2]) << 8) | uint32_t(png[o + 3]);
            };
            const uint32_t len = be32(pos);
            REQUIRE(pos + 12ULL + len <= png.size());
            if (std::memcmp(png.data() + pos + 4, "IDAT", 4) == 0) {
                idat.insert(idat.end(), png.begin() + std::ptrdiff_t(pos + 8),
                            png.begin() + std::ptrdiff_t(pos + 8 + len));
            }
            pos += 12ULL + len;
        }
        auto raw = zlib_decompress(idat);
        REQUIRE(raw.has_value());
        return *raw;
    };
    auto paeth = [](int a, int b, int c) {
        const int p = a + b - c;
        const int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
        if (pa <= pb && pa <= pc) return a;
        if (pb <= pc) return b;
        return c;
    };

    for (int w : {1, 2, 3, 129, 130, 517}) {
        const int h = 12;
        const size_t stride = size_t(w) * 4;
        std::vector<uint8_t> px(stride * h);
        for (int y = 0; y < h; ++y) {
            for (size_t i = 0; i < stride; ++i) {
                uint8_t v = 0;
                if (y == 0) v = 0;                                     // all-zero first row
                else if (y == 1 || y == 2) v = 0;                      // all-zero repeated rows
                else if (y >= 3 && y <= 5) v = uint8_t((i * 7 + 40) & 0xFF);  // repeated nonzero rows
                else if (y == 6) v = 0;                                // None=0 after nonzero row
                else if (y == 7) v = uint8_t(i < 4 ? i + 1 : 0x80);    // ties / early exits
                else v = uint8_t(((i + y * 131) * 2654435761u) >> 16); // pseudo-random
                px[y * stride + i] = v;
            }
        }
        const auto png = encode_png_rgba8(w, h, px);
        const auto raw = extract_idat(png);
        REQUIRE_EQ(raw.size(), (stride + 1) * h);
        for (int y = 0; y < h; ++y) {
            const uint8_t* row = px.data() + y * stride;
            const uint8_t* up = y > 0 ? row - stride : nullptr;
            uint64_t best_sad = ~0ULL;
            int best_ft = -1;
            std::vector<uint8_t> best_res;
            for (int ft = 0; ft <= 4; ++ft) {
                uint64_t sad = 0;
                std::vector<uint8_t> res(stride);
                for (size_t i = 0; i < stride; ++i) {
                    const int a = i >= 4 ? row[i - 4] : 0;
                    const int b = up ? up[i] : 0;
                    const int c = (up && i >= 4) ? up[i - 4] : 0;
                    int pred = 0;
                    if (ft == 1) pred = a;
                    else if (ft == 2) pred = b;
                    else if (ft == 3) pred = (a + b) / 2;
                    else if (ft == 4) pred = paeth(a, b, c);
                    const uint8_t d = uint8_t(int(row[i]) - pred);
                    res[i] = d;
                    const int s = int(int8_t(d));
                    sad += uint64_t(s < 0 ? -s : s);
                }
                if (sad < best_sad) {
                    best_sad = sad;
                    best_ft = ft;
                    best_res = std::move(res);
                }
            }
            const uint8_t* got = raw.data() + size_t(y) * (stride + 1);
            CHECK_EQ(int(got[0]), best_ft);
            CHECK(std::memcmp(got + 1, best_res.data(), stride) == 0);
        }
        auto dec = decode_png_rgba8(png);
        REQUIRE(dec.has_value());
        CHECK(dec->rgba8 == px);
    }
}

TEST_CASE("paint: to_straight_rgba 8-pixel blocks & reused buffer match scalar reference") {
    using namespace toy::paint;
    for (int w : {1, 7, 8, 9, 15, 16, 17, 31}) {
        Bitmap bmp(w, 3, toy::css::Color::transparent());
        auto& px = bmp.premul_pixels();
        for (size_t p = 0; p < px.size() / 4; ++p) {
            static constexpr uint8_t kAlphas[8] = {255, 255, 0, 0, 1, 128, 254, 255};
            const uint8_t a = kAlphas[p % 8];
            px[p * 4 + 0] = uint8_t((p * 13) % (unsigned(a) + 1));
            px[p * 4 + 1] = uint8_t((p * 29) % (unsigned(a) + 1));
            px[p * 4 + 2] = uint8_t((p * 47) % (unsigned(a) + 1));
            px[p * 4 + 3] = a;
        }
        const auto got = bmp.to_straight_rgba();
        REQUIRE_EQ(got.size(), px.size());
        for (size_t i = 0; i < px.size(); i += 4) {
            const uint32_t a = px[i + 3];
            for (int c = 0; c < 3; ++c) {
                const uint8_t want = a == 0 ? 0
                    : (a == 255 ? px[i + c]
                                : uint8_t(std::min(255u, (px[i + c] * 255u + a / 2u) / a)));
                CHECK_EQ(unsigned(got[i + c]), unsigned(want));
            }
            CHECK_EQ(unsigned(got[i + 3]), a);
        }
        // Reused buffer: shrink from a larger allocation then grow back, no stale tail bytes.
        std::vector<uint8_t> reuse(4096, 0xAB);
        bmp.to_straight_rgba(reuse);
        CHECK(reuse == got);
        Bitmap tiny(1, 1, toy::css::Color{10, 20, 30, 255});
        tiny.to_straight_rgba(reuse);
        CHECK_EQ(reuse.size(), size_t{4});
        bmp.to_straight_rgba(reuse);
        CHECK(reuse == got);
    }
}

TEST_CASE("paint: GlyphCache L1 direct-map & clear() preserve exact rasterized coverage") {
    using namespace toy::paint;
    auto fm = shared_test_fonts();
    const FontFace face = fm->select({}, 400, toy::style::FontStyle::kNormal);
    if (!face.font) return;  // fontless CI image: tofu path covered elsewhere
    GlyphCache gc;
    const auto& a0 = gc.get(face, face.font->glyph_index('A'), 16.0);
    const auto copy_a0 = a0;
    CHECK_EQ(&gc.get(face, face.font->glyph_index('A'), 16.0), &a0);  // L1 hit
    // Evict L1 slot with other sizes/glyphs; unordered_map address stays stable.
    for (int sz = 8; sz <= 40; ++sz) {
        (void)gc.get(face, face.font->glyph_index('g'), double(sz));
    }
    const auto& a1 = gc.get(face, face.font->glyph_index('A'), 16.0);
    CHECK_EQ(&a1, &a0);
    CHECK(a1.coverage == copy_a0.coverage);
    gc.clear();
    CHECK_EQ(gc.size(), size_t{0});
    const auto& a2 = gc.get(face, face.font->glyph_index('A'), 16.0);
    CHECK_EQ(gc.size(), size_t{1});
    CHECK_EQ(a2.left, copy_a0.left);
    CHECK_EQ(a2.top, copy_a0.top);
    CHECK_EQ(a2.width, copy_a0.width);
    CHECK_EQ(a2.height, copy_a0.height);
    CHECK(a2.coverage == copy_a0.coverage);
}

TEST_CASE("style: FontFamilyList CoW default & TextPaintStyle roundtrip preserve DejaVu Sans") {
    using namespace toy;
    style::ComputedStyle def;
    REQUIRE_EQ(def.font_families.size(), size_t{2});
    CHECK_EQ(def.font_families[0], "DejaVu Sans");
    CHECK_EQ(def.font_families[1], "sans-serif");
    auto sp = def.font_families.shared();
    REQUIRE(sp != nullptr);
    CHECK_EQ((*sp)[0], "DejaVu Sans");
    // Inherited copy shares the same underlying list; default == explicit default list.
    style::ComputedStyle child;
    child.copy_inherited_from(def);
    CHECK(child.font_families == def.font_families);
    CHECK(child.font_families == style::FontFamilyList({"DejaVu Sans", "sans-serif"}));
    const auto tps = paint::TextPaintStyle::from(def);
    REQUIRE_EQ(tps.families().size(), size_t{2});
    CHECK_EQ(tps.families()[0], "DejaVu Sans");
    const auto rt = tps.to_computed_style();
    CHECK(rt.font_families == def.font_families);
    // Non-inherited override detaches cleanly without mutating the parent list.
    child.font_families = style::FontFamilyList({"serif"});
    CHECK_EQ(child.font_families.size(), size_t{1});
    CHECK_EQ(def.font_families[0], "DejaVu Sans");
    // Default-constructed TextPaintStyle still defaults to {"sans-serif"}.
    const paint::TextPaintStyle raw;
    CHECK_EQ(raw.families().size(), size_t{1});
    CHECK_EQ(raw.to_computed_style().font_families[0], "sans-serif");
}

TEST_CASE("layout: deeply nested inline-blocks grow IFC pool without invalidating outer atoms") {
    using namespace toy;
    // Outer IFC holds word/open atoms across 4 nested inline-block BFC levels (forces
    // deque growth past initial capacity while outer sc.atoms / sc.line remain live).
    std::string html =
        "<html><head><style>"
        ".ib { display: inline-block; border: 1px solid #123456; padding: 2px; }"
        "span { vertical-align: middle; }"
        "</style></head><body><div id='root'>"
        "before <span>alpha <span class='ib'>L1 word <span class='ib'>L2 word "
        "<span class='ib'>L3 word <span class='ib'>L4 word</span> tail4</span> tail3</span>"
        " tail2</span> omega</span> after</div></body></html>";
    // Also compare against BuiltinTextMeasurer (no TTF dependency) for exact box parity.
    auto doc1 = html::TreeBuilder(html).parse();
    auto doc2 = html::TreeBuilder(html).parse();
    auto st1 = style::build_style_tree(doc1);
    auto st2 = style::build_style_tree(doc2);
    layout::LayoutOptions opts;
    opts.viewport_width = 320.0;
    opts.viewport_height = 600.0;
    layout::LayoutTree lt1 = layout::build_and_layout(st1, layout::BuiltinTextMeasurer{}, opts);
    layout::LayoutTree lt2 = layout::build_and_layout(st2, layout::BuiltinTextMeasurer{}, opts);
    // Moving LayoutTree must preserve interned tag string_views.
    layout::LayoutTree moved = std::move(lt1);
    CHECK_EQ(moved.boxes().size(), lt2.boxes().size());
    for (size_t i = 1; i < moved.boxes().size(); ++i) {
        CHECK(describe_box(moved.boxes()[i]) == describe_box(lt2.boxes()[i]));
        if (moved.boxes()[i].dom_node) {
            CHECK(moved.boxes()[i].tag == doc1.tag_name(moved.boxes()[i].dom_node));
        }
    }
    int inline_blocks = 0;
    for (const auto& b : moved.boxes()) {
        if (b.type == layout::BoxType::kInlineBlock) ++inline_blocks;
    }
    CHECK_EQ(inline_blocks, 4);
}

TEST_CASE("layout: O(N) list ordinals, pre-wrap tabs & has_inline_children flags") {
    using namespace toy;
    const std::string html =
        "<html><head><style>"
        "ol { margin: 0; padding-left: 40px; }"
        "li { display: list-item; list-style-type: decimal; }"
        ".skip { display: block; }"
        "pre { white-space: pre-wrap; font-family: monospace; font-size: 10px; width: 120px; }"
        "</style></head><body>"
        "<ol id='o'><li>one</li><div class='skip'>sep</div><li>two</li> stray <li>three</li></ol>"
        "<pre id='p'>a\tb\n\tc</pre>"
        "<div id='empty'></div><div id='inl'>hi <b>there</b></div>"
        "</body></html>";
    auto doc = html::TreeBuilder(html).parse();
    auto st = style::build_style_tree(doc);
    layout::LayoutOptions opts;
    opts.viewport_width = 400.0;
    auto lt = layout::build_and_layout(st, layout::BuiltinTextMeasurer{}, opts);

    std::vector<std::string> markers;
    for (const auto& b : lt.boxes()) {
        if (b.type == layout::BoxType::kListMarker) markers.push_back(b.text);
        if (b.id == layout::kNullBox || b.type == layout::BoxType::kLineBox) continue;
        if (b.type == layout::BoxType::kInlineBlock && b.parent != layout::kNullBox &&
            lt[b.parent].type == layout::BoxType::kLineBox) {
            continue;  // detached/reparented fragments checked below via non-line parents
        }
        if (lt[b.parent].type == layout::BoxType::kLineBox) continue;
        bool expect_inline = false;
        bool became_ifc = false;
        for (auto c : b.children) {
            if (lt[c].is_inline_level()) expect_inline = true;
            if (lt[c].type == layout::BoxType::kLineBox) became_ifc = true;
        }
        // IFC containers had inline children at box-tree build, replaced by LineBoxes.
        if (became_ifc) {
            CHECK(b.has_inline_children);
            continue;
        }
        CHECK_EQ(b.has_inline_children, expect_inline);
    }
    REQUIRE_EQ(markers.size(), size_t{3});
    CHECK_EQ(markers[0], "1. ");
    CHECK_EQ(markers[1], "2. ");
    CHECK_EQ(markers[2], "3. ");

    // Tab stops: 'a' at col 0 -> 7 spaces; '\n' resets col -> 8 spaces.
    std::vector<std::string> pre_runs;
    const auto pre_dom = style::query_selector(doc, doc.root(), "#p");
    for (const auto& b : lt.boxes()) {
        if (b.type == layout::BoxType::kText && b.dom_node && doc.parent(b.dom_node) == pre_dom &&
            !b.text.empty() &&
            b.border_box.width > 0.0) {
            pre_runs.push_back(b.text);
        }
    }
    bool saw7 = false, saw8 = false;
    for (const auto& t : pre_runs) {
        if (t == std::string(7, ' ')) saw7 = true;
        if (t == std::string(8, ' ')) saw8 = true;
    }
    CHECK(saw7);
    CHECK(saw8);
}

TEST_CASE("bench: layout sub-timers bounded by layout_ms and hashes remain deterministic") {
    using namespace toy;
    const auto page = browser::generate_bench_page(browser::BenchScale::kMedium);
    const auto r = browser::run_bench_once(page.html, 1280, 2400);
    const auto& p = r.profile;
    CHECK(p.layout_box_tree_ms > 0.0);
    CHECK(p.layout_ifc_ms > 0.0);
    CHECK(p.layout_box_tree_ms + p.layout_ifc_ms <= p.layout_ms + 1e-6);
    const auto r2 = browser::run_bench_once(page.html, 1280, 2400);
    CHECK_EQ(r.layout_hash, r2.layout_hash);
    CHECK_EQ(r.png_bytes, r2.png_bytes);
}

TEST_CASE("layout/paint: build_*_into reuse capacity & match fresh builds after DOM churn") {
    using namespace toy;
    browser::TabOptions topts;
    topts.viewport_width = 800;
    topts.viewport_height = 600;
    browser::Tab tab(topts);
    tab.load_html(
        "<html><head><style>.ib{display:inline-block;width:90px;border:1px solid red;}"
        "b{text-decoration:underline;}</style></head><body>"
        "<div id='host'><p>Hello <b>world</b> one</p><span class='ib'>box <i>a</i></span></div>"
        "</body></html>");
    (void)tab.render(false);
    auto* doc = tab.document();
    REQUIRE(doc != nullptr);
    const auto host = style::query_selector(*doc, doc->root(), "#host");
    REQUIRE(host);
    // First full relayout via build_and_layout_into reuses outer boxes_ allocation.
    (void)tab.eval(
        "const h = document.getElementById('host');"
        "for (let i = 0; i < 40; i++) {"
        "  const d = document.createElement('div');"
        "  d.innerHTML = '<p>item <b>' + i + '</b> text</p><span class=ib>x y</span>';"
        "  h.appendChild(d);"
        "}");
    auto bmp_a = tab.render(true);
    const auto* lt_a = tab.layout();
    REQUIRE(lt_a != nullptr);
    const auto hash_big = browser::layout_geometry_hash(*lt_a);

    auto st_fresh = style::build_style_tree(*doc);
    paint::TrueTypeTextMeasurer tm(std::make_shared<paint::FontManager>());
    layout::LayoutOptions lopts;
    lopts.viewport_width = 800.0;
    lopts.viewport_height = 600.0;
    layout::LayoutTree fresh_lt = layout::build_and_layout(st_fresh, tm, lopts);
    CHECK_EQ(browser::layout_geometry_hash(fresh_lt), hash_big);

    // Shrink DOM then regrow: retained DisplayList storage pointer stays identical when
    // capacity suffices, and emitted items match a from-scratch DisplayList item-for-item.
    (void)tab.eval("document.getElementById('host').innerHTML = '<p>tiny</p>';");
    (void)tab.render(true);
    (void)tab.eval(
        "const h2 = document.getElementById('host');"
        "h2.innerHTML = '<p>Hello <b>world</b> one</p><span class=ib>box <i>a</i></span>';"
        "for (let i = 0; i < 40; i++) {"
        "  const d = document.createElement('div');"
        "  d.innerHTML = '<p>item <b>' + i + '</b> text</p><span class=ib>x y</span>';"
        "  h2.appendChild(d);"
        "}");
    auto bmp_b = tab.render(true);
    const auto* lt_b = tab.layout();
    REQUIRE(lt_b != nullptr);
    CHECK_EQ(browser::layout_geometry_hash(*lt_b), hash_big);
    CHECK_EQ(bmp_a.width(), bmp_b.width());
    CHECK_EQ(bmp_a.height(), bmp_b.height());
    CHECK(bmp_a.premul_pixels() == bmp_b.premul_pixels());

    paint::DisplayList reused;
    paint::build_display_list_into(fresh_lt, 800, 600, reused);
    const auto* buf = reused.items.data();
    const auto cap = reused.items.capacity();
    const auto debug_a = reused.to_debug_string();
    paint::build_display_list_into(fresh_lt, 800, 600, reused);
    CHECK_EQ(reused.items.data(), buf);
    CHECK_EQ(reused.items.capacity(), cap);
    CHECK_EQ(reused.to_debug_string(), debug_a);
}

TEST_CASE("paint: Bitmap reset reuses pixel capacity and clear_rect touches only sub-rect") {
    using namespace toy;
    using css::Color;
    const Color red{200, 10, 20, 255};
    const Color green{0, 180, 40, 255};
    const Color blue{0, 0, 255, 255};
    paint::Bitmap bmp(64, 48, red);
    const auto* base = bmp.premul_pixels().data();
    const size_t cap = bmp.premul_pixels().capacity();

    bmp.reset(32, 24, green);
    CHECK_EQ(bmp.width(), 32);
    CHECK_EQ(bmp.height(), 24);
    CHECK_EQ(bmp.premul_pixels().data(), base);
    for (size_t i = 0; i < bmp.premul_pixels().size(); i += 4) {
        CHECK((bmp.premul_pixels()[i] == 0 && bmp.premul_pixels()[i + 1] == 180 &&
               bmp.premul_pixels()[i + 2] == 40 && bmp.premul_pixels()[i + 3] == 255));
    }

    bmp.clear_rect(4, 4, 12, 8, blue);
    for (int y = 0; y < 24; ++y) {
        for (int x = 0; x < 32; ++x) {
            const size_t i = (static_cast<size_t>(y) * 32 + static_cast<size_t>(x)) * 4;
            const bool inside = x >= 4 && x < 12 && y >= 4 && y < 8;
            CHECK_EQ(bmp.premul_pixels()[i + 1], inside ? 0 : 180);
            CHECK_EQ(bmp.premul_pixels()[i + 2], inside ? 255 : 40);
        }
    }
    // Out-of-range & empty rects are no-ops; regrowing within 64x48 retains allocation.
    bmp.clear_rect(-5, -5, 0, 0, red);
    bmp.clear_rect(50, 50, 100, 100, red);
    bmp.reset(64, 48, red);
    CHECK_EQ(bmp.premul_pixels().data(), base);
    CHECK_EQ(bmp.premul_pixels().capacity(), cap);
}

TEST_CASE("tab: render_ref caches clean frames and owned render() copies without draining") {
    using namespace toy;
    const auto page = browser::generate_bench_page(browser::BenchScale::kSmall);
    auto tab = make_tab(1280, 800);
    REQUIRE(tab.load_html(page.html, "https://bench.local/"));
    const paint::Bitmap& f0 = tab.render_ref(false);
    const auto* surf = f0.premul_pixels().data();
    const auto copy0 = f0.premul_pixels();
    const auto r0 = tab.stats().rasterizations;
    const auto d0 = tab.stats().display_list_builds;
    const auto h0 = tab.stats().cached_frame_hits;

    const paint::Bitmap& f1 = tab.render_ref(false);
    CHECK_EQ(f1.premul_pixels().data(), surf);
    CHECK_EQ(tab.stats().rasterizations, r0);
    CHECK_EQ(tab.stats().display_list_builds, d0);
    CHECK_EQ(tab.stats().cached_frame_hits, h0 + 1);

    // Establish an inline color once, then rewriting the identical value must not invalidate
    // style, display list, or the retained frame.
    REQUIRE(tab.eval("const el = document.querySelector('.price');"
                     "el.style.color = getComputedStyle(el).color;").ok);
    (void)tab.render_ref(false);
    const auto r_after_prime = tab.stats().rasterizations;
    const auto d_after_prime = tab.stats().display_list_builds;
    REQUIRE(tab.eval("const el = document.querySelector('.price');"
                     "el.style.color = getComputedStyle(el).color;").ok);
    (void)tab.render_ref(false);
    CHECK_EQ(tab.stats().rasterizations, r_after_prime);
    CHECK_EQ(tab.stats().display_list_builds, d_after_prime);

    // Owned render() returns an independent copy; retained surface stays intact & cached.
    paint::Bitmap owned = tab.render(false);
    CHECK(owned.premul_pixels().data() != surf);
    CHECK(owned.premul_pixels() == copy0);
    CHECK_EQ(tab.stats().rasterizations, r_after_prime);
    const paint::Bitmap& f2 = tab.render_ref(false);
    CHECK_EQ(f2.premul_pixels().data(), surf);
    CHECK_EQ(tab.stats().rasterizations, r_after_prime);
    CHECK(tab.stats().cached_frame_hits >= h0 + 3);
}

TEST_CASE("tab: zero-copy scroll re-render matches full-page rows and fresh-tab fractional scroll") {
    using namespace toy;
    const auto page = browser::generate_bench_page(browser::BenchScale::kMedium);
    auto tab = make_tab(800, 500);
    REQUIRE(tab.load_html(page.html, "https://bench.local/"));
    const auto initial_top = tab.render_ref(false).premul_pixels();
    const auto dl0 = tab.stats().display_list_builds;
    const auto r0 = tab.stats().rasterizations;

    REQUIRE(tab.scroll_to(137.0));
    const paint::Bitmap& scrolled = tab.render_ref(false);
    CHECK_EQ(tab.stats().display_list_builds, dl0);  // scroll never rebuilds DisplayList
    CHECK_EQ(tab.stats().rasterizations, r0 + 1);

    auto fresh137 = make_tab(800, 500);
    REQUIRE(fresh137.load_html(page.html, "https://bench.local/"));
    REQUIRE(fresh137.scroll_to(137.0));
    CHECK(scrolled.premul_pixels() == fresh137.render(false).premul_pixels());

    const paint::Bitmap& full = tab.render_ref(true);
    auto fresh_full_tab = make_tab(800, 500);
    REQUIRE(fresh_full_tab.load_html(page.html, "https://bench.local/"));
    CHECK(full.premul_pixels() == fresh_full_tab.render(true).premul_pixels());

    // Back to top via zero-copy offset matches the initial viewport snapshot byte-for-byte.
    REQUIRE(tab.scroll_to(0.0));
    const paint::Bitmap& top = tab.render_ref(false);
    CHECK(top.premul_pixels() == initial_top);
    CHECK_EQ(tab.stats().display_list_builds, dl0);

    // Fractional scroll: retained re-render must equal a fresh tab's first render exactly.
    REQUIRE(tab.scroll_to(42.5));
    const paint::Bitmap& frac_retained = tab.render_ref(false);
    auto fresh = make_tab(800, 500);
    REQUIRE(fresh.load_html(page.html, "https://bench.local/"));
    REQUIRE(fresh.scroll_to(42.5));
    const paint::Bitmap frac_fresh = fresh.render(false);
    CHECK(frac_retained.premul_pixels() == frac_fresh.premul_pixels());
}

TEST_CASE("tab: retained dirty-rect repaints are pixel-identical to fresh oracle across mutations") {
    using namespace toy;
    const std::string html = R"HTML(<!doctype html><html><head><style>
      body { margin: 0; font: 14px/1.37 "DejaVu Sans", sans-serif; background: #fff; }
      #outer { margin: 13.4px 0 0 17.6px; width: 560.5px; padding: 9.3px;
               border: 3px dashed #334155; background: #f8fafc; }
      .card { margin: 7.6px 5.2px; padding: 6.4px; border: 2px solid #0ea5e9;
              background: #ffffff; overflow: hidden; width: 240.3px; height: 78.7px; }
      #c2 { border-style: double; border-width: 4px; opacity: 0.72; }
      #c3 { border-style: groove; border-width: 3px; width: 480.7px; }
      .price { font-weight: 700; color: #111827; }
      .right-edge { margin-left: 190.2px; }
      .bottom-edge { display: block; margin-top: 18.3px; }
      ul { margin: 4.5px 0; padding-left: 22.4px; }
      li.c { list-style-type: circle; }
      .deco { text-decoration: underline; }
      .alt .price { color: #b91c1c; }
    </style></head><body>
      <div id="outer">
        <div class="card" id="c1"><span class="price" id="p1">$19.99</span>
          <span class="right-edge price" id="p2">R</span><span class="bottom-edge" id="p3">Bottom</span></div>
        <div class="card" id="c2"><span class="deco" id="d1">Fancy <b>inline</b> deco</span>
          <ul><li id="m1">disc</li><li class="c" id="m2">circle</li></ul></div>
        <div class="card" id="c3"><img id="im" src="missing.png" width="90" height="40">
          <span id="bg_target">target</span></div>
      </div>
    </body></html>)HTML";

    auto retained = make_tab(640, 480);
    auto fresh_oracle = [&]() {
        browser::TabOptions o;
        o.viewport_width = 640;
        o.viewport_height = 480;
        o.shared_fonts = shared_test_fonts();
        return std::make_unique<browser::Tab>(o);
    };
    auto oracle = fresh_oracle();
    REQUIRE(retained.load_html(html, "https://t.local/"));
    REQUIRE(oracle->load_html(html, "https://t.local/"));
    (void)retained.render_ref(false);

    const std::vector<std::string> scripts = {
        "document.getElementById('p1').style.color = '#dc2626';",
        "document.getElementById('p2').style.color = '#059669';",
        "document.getElementById('p3').style.color = '#7c3aed';",
        "document.getElementById('bg_target').style.backgroundColor = 'rgba(250, 204, 21, 0.6)';",
        "document.getElementById('bg_target').style.backgroundColor = 'rgba(14, 165, 233, 0.6)';",
        "document.getElementById('outer').style.borderColor = '#e11d48';",
        "document.getElementById('outer').style.borderStyle = 'dotted';",
        "document.getElementById('outer').style.borderStyle = 'solid';",
        "document.getElementById('c2').style.opacity = '0.41';",
        "document.getElementById('c1').style.opacity = '0.55';",
        "document.getElementById('c1').style.opacity = '1';",
        "document.getElementById('m2').style.color = '#9333ea';",
        "document.getElementById('m2').style.visibility = 'hidden';",
        "document.getElementById('m2').style.visibility = 'visible';",
        "document.getElementById('d1').style.color = '#b45309';",
        "document.getElementById('d1').style.textDecoration = 'line-through';",
        "document.getElementById('outer').className = 'alt';",
        "document.getElementById('p1').textContent = '$24.50';",
        "document.getElementById('outer').className = '';",
        "document.getElementById('c2').style.opacity = '0.72';",
    };

    const auto d0 = retained.stats().dirty_rect_rasters;
    for (size_t step = 0; step < scripts.size(); ++step) {
        auto r1 = retained.eval(scripts[step]);
        auto r2 = oracle->eval(scripts[step]);
        REQUIRE(r1.ok);
        REQUIRE(r2.ok);
        // Rebuild oracle from scratch (fresh load + all scripts up to step) so its render
        // can never reuse any retained state from earlier steps.
        if (step % 3 == 2) {
            oracle = fresh_oracle();
            REQUIRE(oracle->load_html(html, "https://t.local/"));
            for (size_t k = 0; k <= step; ++k) REQUIRE(oracle->eval(scripts[k]).ok);
        }
        const paint::Bitmap& got = retained.render_ref(false);
        const paint::Bitmap want = oracle->render(false);
        REQUIRE_EQ(got.width(), want.width());
        REQUIRE_EQ(got.height(), want.height());
        if (got.premul_pixels() != want.premul_pixels()) {
            for (size_t i = 0; i < got.premul_pixels().size(); i += 4) {
                if (std::memcmp(got.premul_pixels().data() + i, want.premul_pixels().data() + i, 4) != 0) {
                    const size_t px = i / 4;
                    std::fprintf(stderr, "step %zu first pixel diff at (%zu, %zu)\n", step,
                                 px % 640, px / 640);
                    break;
                }
            }
            CHECK(false);
            return;
        }
        // Repeat render without changes is served from retained frame cache.
        (void)retained.render_ref(false);
        CHECK(retained.render_ref(false).premul_pixels() == want.premul_pixels());
    }
    CHECK(retained.stats().dirty_rect_rasters > d0);
    CHECK(retained.stats().cached_frame_hits > 0);
}

TEST_CASE("paint: compute_meta_damage + clipped replay matches full render on randomized scenes") {
    using namespace toy;
    auto& fonts = *shared_test_fonts();
    paint::GlyphCache cache;
    constexpr int kW = 160, kH = 120;
    const css::Color bg{255, 255, 255, 255};
    uint64_t rng = 0x123456789abcdef0ULL;
    auto next_u = [&]() {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return static_cast<uint32_t>(rng >> 32);
    };
    auto coord = [&]() {
        static constexpr double kFrac[6] = {0.0, 0.1, 0.25, 0.5, 0.7, 0.125};
        return static_cast<double>(static_cast<int>(next_u() % 175) - 10) +
               kFrac[next_u() % 6];
    };
    auto color = [&]() {
        return css::Color{static_cast<uint8_t>(next_u() & 255),
                          static_cast<uint8_t>(next_u() & 255),
                          static_cast<uint8_t>(next_u() & 255),
                          static_cast<uint8_t>(96 + (next_u() % 160))};
    };
    const std::vector<std::string> words = {"$19.99", "Sale", "Agj", "xy", "Price"};
    const style::BorderStyle kStyles[6] = {
        style::BorderStyle::kSolid,  style::BorderStyle::kDashed, style::BorderStyle::kDotted,
        style::BorderStyle::kDouble, style::BorderStyle::kGroove, style::BorderStyle::kInset};

    size_t partial_hits = 0, empty_hits = 0, full_fallbacks = 0;
    for (int round = 0; round < 90; ++round) {
        std::vector<paint::DisplayItem> seq;
        const bool sparse = (round % 2 == 0);  // sparse -> partial rects; dense -> >45% full fallback
        int clip_depth = 0, op_depth = 0;
        const int item_budget = sparse ? 12 : 28;
        for (int n = 0; n < item_budget; ++n) {
            const uint32_t pick = next_u() % 10;
            if (pick == 0 && clip_depth < 2) {
                paint::DisplayItem it;
                it.op = paint::PaintOp::kPushClip;
                it.rect = layout::Rect{coord(), coord(),
                                       sparse ? 20.0 + (next_u() % 45) : 30.0 + (next_u() % 100),
                                       sparse ? 16.0 + (next_u() % 35) : 25.0 + (next_u() % 70)};
                seq.push_back(it);
                ++clip_depth;
            } else if (pick == 1 && clip_depth > 0) {
                paint::DisplayItem it;
                it.op = paint::PaintOp::kPopClip;
                seq.push_back(it);
                --clip_depth;
            } else if (pick == 2 && op_depth < 1) {
                paint::DisplayItem it;
                it.op = paint::PaintOp::kBeginOpacity;
                it.opacity = 0.25 + static_cast<double>(next_u() % 70) / 100.0;
                seq.push_back(it);
                ++op_depth;
            } else if (pick == 3 && op_depth > 0) {
                paint::DisplayItem it;
                it.op = paint::PaintOp::kEndOpacity;
                seq.push_back(it);
                --op_depth;
            } else {
                paint::DisplayItem it;
                const double w = sparse ? 3.0 + static_cast<double>(next_u() % 18) + 0.3 * (next_u() % 3)
                                        : 4.0 + static_cast<double>(next_u() % 80) + 0.3 * (next_u() % 3);
                const double h = sparse ? 3.0 + static_cast<double>(next_u() % 14) + 0.2 * (next_u() % 4)
                                        : 4.0 + static_cast<double>(next_u() % 50) + 0.2 * (next_u() % 4);
                it.rect = layout::Rect{coord(), coord(), w, h};
                it.baseline = it.rect.y + h * 0.7;
                it.color = color();
                it.opacity = (next_u() % 4 == 0) ? 0.5 : 1.0;
                it.font.font_size = 10.0 + static_cast<double>(next_u() % 12);
                const uint32_t kind = next_u() % 5;
                if (kind == 0) {
                    it.op = paint::PaintOp::kFillRect;
                } else if (kind == 1) {
                    it.op = paint::PaintOp::kDrawBorder;
                    const uint32_t bw_mod = sparse ? 3 : 5;
                    it.widths = layout::EdgeSizes{
                        static_cast<double>(next_u() % bw_mod), static_cast<double>(next_u() % bw_mod),
                        static_cast<double>(next_u() % bw_mod), static_cast<double>(next_u() % bw_mod)};
                    const auto s0 = kStyles[next_u() % 6];
                    it.border_styles = {s0, kStyles[next_u() % 6], s0, kStyles[next_u() % 6]};
                    it.border_colors = {color(), color(), color(), color()};
                } else if (kind == 2) {
                    it.op = paint::PaintOp::kDrawReplaced;
                    const uint32_t mk = next_u() % 4;
                    it.widths.top = mk == 3 ? 0.0
                                            : 100.0 + static_cast<double>(
                                                  mk == 0   ? style::ListStyleType::kDisc
                                                  : mk == 1 ? style::ListStyleType::kCircle
                                                            : style::ListStyleType::kSquare);
                } else if (kind == 3) {
                    it.op = paint::PaintOp::kDrawText;
                    it.text = words[next_u() % words.size()];
                    it.font.font_weight = (next_u() % 2) ? 700 : 400;
                    // Honor DisplayItem contract: rect is the line fragment box spanning the
                    // full measured run advance (as LayoutBox::border_box does in real IFC).
                    it.rect.width = std::max(
                        it.rect.width,
                        static_cast<double>(it.text.size()) * it.font.font_size * 0.75);
                    it.rect.height = std::max(it.rect.height, it.font.font_size * 1.2);
                    it.baseline = it.rect.y + it.font.font_size;
                } else {
                    it.op = paint::PaintOp::kDrawLine;
                    it.widths.top = 1.0 + static_cast<double>(next_u() % 3);
                }
                seq.push_back(std::move(it));
            }
        }
        while (op_depth-- > 0) {
            paint::DisplayItem it;
            it.op = paint::PaintOp::kEndOpacity;
            seq.push_back(it);
        }
        while (clip_depth-- > 0) {
            paint::DisplayItem it;
            it.op = paint::PaintOp::kPopClip;
            seq.push_back(it);
        }

        auto build = [&](const std::vector<paint::DisplayItem>& src) {
            paint::DisplayList dl;
            dl.width = kW;
            dl.height = kH;
            dl.canvas_color = bg;
            dl.begin_rebuild(src.size());
            for (const auto& it : src) dl.push(it);
            dl.finish_rebuild();
            return dl;
        };
        paint::DisplayList dl_a = build(seq);
        std::vector<paint::DisplayItem> seq_b = seq;
        const uint32_t mode = next_u() % 6;
        if (mode != 0) {
            // Mutate 1-3 items while keeping the op stream & item count identical.
            const int edits = 1 + static_cast<int>(next_u() % 3);
            for (int e = 0; e < edits; ++e) {
                auto& it = seq_b[next_u() % seq_b.size()];
                switch (it.op) {
                    case paint::PaintOp::kBeginOpacity:
                        it.opacity = it.opacity > 0.5 ? 0.3 : 0.85;
                        break;
                    case paint::PaintOp::kDrawBorder:
                        if (next_u() % 2) it.border_colors = {color(), color(), color(), color()};
                        else it.color = color();
                        break;
                    case paint::PaintOp::kDrawText:
                        if (next_u() % 2) it.text = words[next_u() % words.size()];
                        else it.color = color();
                        break;
                    case paint::PaintOp::kPopClip:
                    case paint::PaintOp::kEndOpacity:
                        it.color = color();
                        break;
                    default:
                        it.color = color();
                        break;
                }
            }
        }
        if (mode == 5) {
            // Also exercise item-count growth -> conservative full-frame fallback.
            paint::DisplayItem extra;
            extra.op = paint::PaintOp::kFillRect;
            extra.rect = layout::Rect{3.0, 3.0, 20.0, 20.0};
            extra.color = color();
            seq_b.push_back(extra);
        }
        paint::DisplayList dl_b = build(seq_b);

        const double dy = (round % 3 == 0) ? 0.0 : (round % 3 == 1 ? -17.0 : -11.5);
        paint::RenderView full_view;
        full_view.offset_y = dy;
        paint::Bitmap retained(kW, kH, bg);
        paint::render_display_list(dl_a, retained, fonts, &cache, full_view);
        paint::Bitmap want(kW, kH, bg);
        paint::render_display_list(dl_b, want, fonts, &cache, full_view);

        const paint::DamageRect dmg = paint::compute_meta_damage(dl_a.meta, dl_b, fonts, kW, kH, dy);
        if (dmg.empty()) {
            ++empty_hits;
        } else if (dmg.full) {
            ++full_fallbacks;
            retained.reset(kW, kH, bg);
            paint::render_display_list(dl_b, retained, fonts, &cache, full_view);
        } else {
            ++partial_hits;
            retained.clear_rect(dmg.x0, dmg.y0, dmg.x1, dmg.y1, bg);
            paint::RenderView pv = full_view;
            pv.clip_to_rect = true;
            pv.clip_x0 = dmg.x0;
            pv.clip_y0 = dmg.y0;
            pv.clip_x1 = dmg.x1;
            pv.clip_y1 = dmg.y1;
            paint::render_display_list(dl_b, retained, fonts, &cache, pv);
        }
        if (retained.premul_pixels() != want.premul_pixels()) {
            for (size_t i = 0; i < want.premul_pixels().size(); i += 4) {
                if (std::memcmp(retained.premul_pixels().data() + i,
                                want.premul_pixels().data() + i, 4) != 0) {
                    const size_t px = i / 4;
                    std::fprintf(stderr,
                                 "round %d mode %u dy=%.1f dmg=(%d,%d..%d,%d full=%d) diff at "
                                 "(%zu,%zu): got %u,%u,%u,%u want %u,%u,%u,%u\n",
                                 round, mode, dy, dmg.x0, dmg.y0, dmg.x1, dmg.y1, int(dmg.full),
                                 px % kW, px / kW, retained.premul_pixels()[i],
                                 retained.premul_pixels()[i + 1], retained.premul_pixels()[i + 2],
                                 retained.premul_pixels()[i + 3], want.premul_pixels()[i],
                                 want.premul_pixels()[i + 1], want.premul_pixels()[i + 2],
                                 want.premul_pixels()[i + 3]);
                    break;
                }
            }
            CHECK(false);
            return;
        }
    }
    CHECK(partial_hits >= 10);
    CHECK(empty_hits >= 5);
    CHECK(full_fallbacks >= 10);
}

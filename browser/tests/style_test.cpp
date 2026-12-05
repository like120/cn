// Phase 4 — Selector matching, cascade, inheritance & computed style tests.
#include <string>
#include <vector>

#include "test_framework.hpp"
#include "toy/css/parser.hpp"
#include "toy/html/parser.hpp"
#include "toy/style/style_tree.hpp"

using namespace toy;

namespace {

struct Fixture {
    dom::Document doc;
    style::StyleTree styles;

    explicit Fixture(std::string_view html, style::StyleContext ctx = {})
        : doc(html::TreeBuilder(html).parse()),
          styles(style::build_style_tree(doc, {}, ctx)) {}

    const style::ComputedStyle& of(std::string_view selector) const {
        const dom::NodeId el = style::query_selector(doc, doc.root(), selector);
        if (!el) throw std::runtime_error("selector matched nothing: " + std::string(selector));
        const style::StyleNodeId sid = styles.style_node_for(el);
        if (!sid) throw std::runtime_error("no style node for: " + std::string(selector));
        return styles[sid].style;
    }
};

}  // namespace

TEST_CASE("style: combinators match right-to-left with backtracking") {
    Fixture f(R"HTML(<div id="outer" class="box">
        <section><p class="a">one</p><p id="target">two</p><span>three</span><p>four</p></section>
        <p>outside</p>
    </div>)HTML");
    const dom::NodeId target = style::query_selector(f.doc, f.doc.root(), "#target");
    CHECK(target);
    // Requires backtracking across multiple div ancestors when the first fails.
    CHECK(style::matches_selector(f.doc, target, css::parse_selectors("div.box > section > p").value()[0]));
    CHECK(style::matches_selector(f.doc, target, css::parse_selectors("p.a + p").value()[0]));
    CHECK(style::matches_selector(f.doc, target, css::parse_selectors("p.a ~ p").value()[0]));
    CHECK(!style::matches_selector(f.doc, target, css::parse_selectors("div > p").value()[0]));
    CHECK(!style::matches_selector(f.doc, target, css::parse_selectors("span + p").value()[0]));
}

TEST_CASE("style: structural & dynamic pseudo-classes") {
    Fixture f(R"HTML(<div>
        <ul>
          <li id="a">A</li>
          <li id="b" class="x">B</li>
          <li id="c">C</li>
          <li id="d" class="x"></li>
        </ul>
        <div><p id="solo">Only</p></div>
        <input id="dis" disabled>
        <input id="chk" type="checkbox" checked>
        <a id="lnk" href="/x">link</a>
        <a id="nolnk">anchor</a>
      </div>)HTML");
    auto q = [&](std::string_view s) { return style::query_selector(f.doc, f.doc.root(), s); };
    auto count = [&](std::string_view s) {
        return style::query_selector_all(f.doc, f.doc.root(), s).size();
    };
    CHECK(q("li:first-child") == q("#a"));
    CHECK(q("li:last-child") == q("#d"));
    CHECK(q("li:nth-child(2n)") == q("#b"));
    CHECK(q("li:nth-last-child(2)") == q("#c"));
    CHECK(q("li:empty") == q("#d"));
    CHECK(q("p:only-child") == q("#solo"));
    CHECK(q("p:only-of-type") == q("#solo"));
    CHECK(q("li:first-of-type") == q("#a"));
    CHECK(q("li:last-of-type") == q("#d"));
    CHECK(q(":root") == q("html"));
    CHECK(q(":disabled") == q("#dis"));
    CHECK(q(":checked") == q("#chk"));
    CHECK(q("a:link") == q("#lnk"));
    CHECK(!q("#nolnk:link"));
    CHECK_EQ(count("li:not(.x)"), size_t{2});
    CHECK_EQ(count(":is(#a, #c)"), size_t{2});
    CHECK_EQ(count(":where(#b, #d)"), size_t{2});

    // Hover propagates from hovered element to all ancestors (CSS2.2 §5.11.3).
    style::DynamicState st;
    st.hovered = q("#b");
    CHECK(style::matches_selector(f.doc, q("ul"), css::parse_selectors("ul:hover").value()[0], st));
    CHECK(style::matches_selector(f.doc, q("html"), css::parse_selectors("html:hover").value()[0], st));
    CHECK(!style::matches_selector(f.doc, q("#a"), css::parse_selectors("#a:hover").value()[0], st));

    // Attribute substring edge cases (Selectors 3 §6.3.2: empty never matches).
    CHECK_EQ(count("[class^='']"), size_t{0});
    CHECK_EQ(count("[class$='']"), size_t{0});
    CHECK_EQ(count("[class*='']"), size_t{0});
    CHECK_EQ(count("[class~='']"), size_t{0});
    CHECK(q("[type|='checkbox']") == q("#chk"));
    CHECK(q("[href^='/X' i]") == q("#lnk"));

    // Invalid selector text sets valid=false.
    bool valid = true;
    CHECK(!style::query_selector(f.doc, f.doc.root(), "div >>", &valid));
    CHECK(!valid);
}

TEST_CASE("style: specificity, source order, and comma selector list independence") {
    Fixture f(R"HTML(<html><head><style>
      #unique, .card { color: red; }
      .card { color: green; }
      p { margin: 5px; }
      p { margin: 9px; }
      .late { color: blue; }
    </style></head><body>
      <div class="card" id="x">A</div>
      <div class="card late" id="y">B</div>
      <div class="card" id="unique">U</div>
      <p id="para">P</p>
    </body></html>)HTML");
    // Comma list `#unique, .card` ≡ `#unique {...} .card {...}`: on .card without
    // id="unique", specificity is (0,1,0); later .card (0,1,0) wins with green.
    CHECK_EQ(f.of("#x").color, (css::Color{0, 128, 0, 255}));
    // Equal specificity (0,1,0): later .late beats earlier .card.
    CHECK_EQ(f.of("#y").color, (css::Color{0, 0, 255, 255}));
    // On id="unique", #unique matches with (1,0,0) -> red.
    CHECK_EQ(f.of("#unique").color, (css::Color{255, 0, 0, 255}));
    // Later equal-specificity margin wins; UA p { margin: 1em } loses to author p.
    CHECK_EQ(f.of("#para").margin.top, style::Size::px(9.0));
}

TEST_CASE("style: !important vs inline style follows CSS 2.2 §6.4.1 origin order") {
    Fixture f(R"HTML(<html><head><style>
      #a { color: blue !important; width: 100px !important; }
      #b { color: blue !important; }
    </style></head><body>
      <div id="a" style="color: red; width: 50px !important">A</div>
      <div id="b" style="color: red !important">B</div>
    </body></html>)HTML");
    // Normal inline style is author-normal: stylesheet !important beats it.
    CHECK_EQ(f.of("#a").color, (css::Color{0, 0, 255, 255}));
    // Inline !important has higher specificity than stylesheet !important.
    CHECK_EQ(f.of("#a").width, style::Size::px(50.0));
    CHECK_EQ(f.of("#b").color, (css::Color{255, 0, 0, 255}));
}

TEST_CASE("style: inheritance of text properties and line-height multiplier vs percent") {
    Fixture f(R"HTML(<html><head><style>
      body { color: #102030; font-size: 20px; border: 4px solid red; margin: 7px; }
      #mul { line-height: 1.5; }
      #pct { line-height: 150%; }
      #mul > span, #pct > span { font-size: 10px; }
    </style></head><body>
      <div id="mul"><span id="ms">M</span></div>
      <div id="pct"><span id="ps">P</span></div>
    </body></html>)HTML");
    const auto& ms = f.of("#ms");
    const auto& ps = f.of("#ps");
    // Inherited color & font-size, non-inherited box properties reset to initial.
    CHECK_EQ(ms.color, (css::Color{0x10, 0x20, 0x30, 255}));
    CHECK_EQ(ms.border_width.left, 0.0);
    CHECK_EQ(ms.margin.top, style::Size::px(0.0));
    // Multiplier 1.5 inherits as multiplier -> 10px * 1.5 = 15px used.
    CHECK(ms.line_height.kind == style::LineHeight::Kind::kMultiplier);
    CHECK_EQ(ms.line_height.value, 1.5);
    // Percentage 150% computes on 20px parent to 30px and inherits as 30px.
    CHECK(ps.line_height.kind == style::LineHeight::Kind::kPx);
    CHECK_EQ(ps.line_height.value, 30.0);
}

TEST_CASE("style: global keywords initial / inherit / unset / revert") {
    Fixture f(R"HTML(<html><head><style>
      body { color: red; margin-left: 13px; }
      #a { color: initial; margin-left: inherit; }
      #b { color: unset; width: unset; }
      p { margin-top: 99px; }
      #c { margin-top: revert; }
    </style></head><body>
      <div id="a">A</div>
      <div id="b">B</div>
      <p id="c">C</p>
    </body></html>)HTML");
    CHECK_EQ(f.of("#a").color, css::Color::black());
    CHECK_EQ(f.of("#a").margin.left, style::Size::px(13.0));
    CHECK_EQ(f.of("#b").color, (css::Color{255, 0, 0, 255}));
    CHECK_EQ(f.of("#b").width, style::Size::auto_());
    // revert rolls back author 99px to UA p { margin-top: 1em } = 16px.
    CHECK_EQ(f.of("#c").margin.top, style::Size::px(16.0));
}

TEST_CASE("style: relative units em/rem/vw/pt resolve at computed-value time") {
    style::StyleContext ctx;
    ctx.viewport_width = 1000;
    ctx.viewport_height = 500;
    Fixture f(R"HTML(<html style="font-size: 20px; margin-left: 2rem"><head><style>
      #box { font-size: 1.5em; padding-left: 2em; margin-top: 1rem; width: 50vw; height: 12pt; }
    </style></head><body><div id="box">X</div></body></html>)HTML",
              ctx);
    const auto& box = f.of("#box");
    CHECK_EQ(box.font_size, 30.0);                       // 1.5em * parent 20px
    CHECK_EQ(box.padding.left, style::Size::px(60.0));   // 2em * own 30px
    CHECK_EQ(box.margin.top, style::Size::px(20.0));     // 1rem = root 20px
    CHECK_EQ(box.width, style::Size::px(500.0));         // 50vw of 1000px
    CHECK_EQ(box.height, style::Size::px(16.0));         // 12pt = 16px
    // rem on the root element's own margin uses its computed font-size (20px).
    CHECK_EQ(f.of("html").margin.left, style::Size::px(40.0));
}

TEST_CASE("style: custom properties var(), fallback, calc() and invalid cycles") {
    Fixture f(R"HTML(<html style="--gap: 12px; --brand: #336699; --a: var(--b); --b: var(--a); --bad: red">
      <head><style>
        #x {
          color: var(--brand);
          width: calc(var(--gap) * 3);
          padding-left: var(--missing, 7px);
          margin-top: var(--a, 5px);
          height: var(--bad);
          background-color: var(--missing-color);
        }
      </style></head><body><div id="x">X</div></body></html>)HTML");
    const auto& x = f.of("#x");
    CHECK_EQ(x.color, (css::Color{0x33, 0x66, 0x99, 255}));
    CHECK_EQ(x.width, style::Size::px(36.0));
    CHECK_EQ(x.padding.left, style::Size::px(7.0));
    // Cyclic custom properties are invalid at computed-value time -> unset (0 margin).
    CHECK_EQ(x.margin.top, style::Size::px(0.0));
    // Substituting "red" into height is invalid at computed-value time -> unset -> auto.
    CHECK_EQ(x.height, style::Size::auto_());
    CHECK_EQ(x.background_color, css::Color::transparent());
}

TEST_CASE("style: mixed-unit calc() resolves against containing block base") {
    Fixture f(R"HTML(<html><head><style>
      #w { font-size: 10px; width: calc(50% - 2 * 1em + (10px / 2)); }
    </style></head><body><div id="w">W</div></body></html>)HTML");
    const auto& w = f.of("#w").width;
    CHECK(w.kind == style::Size::Kind::kCalc);
    // 50% of 400px = 200; - 2*10px + 5px = 185px.
    CHECK_EQ(w.resolve(400.0, 0.0), 185.0);
}

TEST_CASE("style: UA defaults, display:none subtree suppression, media on <style>") {
    style::StyleContext ctx;
    ctx.viewport_width = 800;
    Fixture f(R"HTML(<html><head>
      <style media="print">body { color: red; }</style>
      <style media="(min-width: 600px)">h1 { color: green; }</style>
      <title>Hidden title</title>
    </head><body>
      <h1 id="h">Heading</h1>
      <div id="gone" style="display:none"><p id="inner"><span>secret</span></p></div>
      <table id="t" bgcolor="#ff0000"><tr><td>c</td></tr></table>
      <style>table { background-color: #0000ff; }</style>
      <a id="l" href="/a">link</a>
    </body></html>)HTML",
              ctx);
    CHECK_EQ(f.of("body").margin.top, style::Size::px(8.0));
    CHECK_EQ(f.of("body").color, css::Color::black());  // print media ignored
    CHECK_EQ(f.of("#h").color, (css::Color{0, 128, 0, 255}));
    CHECK_EQ(f.of("#h").font_size, 32.0);
    CHECK_EQ(f.of("#h").font_weight, 700);
    CHECK(f.of("#gone").display == style::Display::kNone);
    CHECK(f.of("#inner").display == style::Display::kNone);
    // Presentational hint bgcolor=red is below ANY author rule (even type selector).
    CHECK_EQ(f.of("#t").background_color, (css::Color{0, 0, 255, 255}));
    CHECK((f.of("#l").text_decoration & style::kDecoUnderline) != 0);
    CHECK_EQ(f.of("#l").color, (css::Color{0, 0, 0xee, 255}));

    // No visible text StyleNodes are emitted from <title>/<style>/<head>.
    for (const auto& n : f.styles.nodes()) {
        if (n.is_text) CHECK(n.text.find("Hidden title") == std::string::npos);
    }
}

TEST_CASE("style: external <link> sheets interleave with <style> in document order") {

    dom::Document doc = html::TreeBuilder(R"HTML(<html><head>
      <link id="l1" rel="stylesheet" href="one.css">
      <style>#x { color: green; }</style>
      <link id="l2" rel="stylesheet" href="two.css">
    </head><body><div id="x">X</div></body></html>)HTML")
                             .parse();
    std::vector<style::ExternalSheet> ext;
    ext.push_back({style::query_selector(doc, doc.root(), "#l1"),
                   css::parse_css("#x { color: red; }", "one.css")});
    ext.push_back({style::query_selector(doc, doc.root(), "#l2"),
                   css::parse_css("#x { color: blue; }", "two.css")});
    auto tree = style::build_style_tree(doc, ext);
    const dom::NodeId x = style::query_selector(doc, doc.root(), "#x");
    CHECK_EQ(tree[tree.style_node_for(x)].style.color, (css::Color{0, 0, 255, 255}));
}

TEST_CASE("style: deep nesting and prefix fuzz do not crash") {
    std::string deep = "<html><body>";
    for (int i = 0; i < 5000; ++i) deep += "<div style='font-size:1em'>";
    deep += "leaf";
    for (int i = 0; i < 5000; ++i) deep += "</div>";
    deep += "</body></html>";
    Fixture f(deep);
    CHECK_EQ(f.of("div div div").font_size, 16.0);

    const std::string sample =
        "<html><head><style>.a > p:nth-child(2n+1):not(.z) { width: calc(100% - var(--x, 8px)); "
        "color: #123; }</style></head><body><div class='a'><p>hi</p><p style='margin: inherit'>yo</p>"
        "</div></body></html>";
    for (size_t i = 0; i <= sample.size(); ++i) {
        Fixture pfx(std::string_view(sample).substr(0, i));
        CHECK(pfx.styles.root() != style::kNullStyleNode);
    }
}

TEST_CASE("style: explicit inherit preserves parent mixed-unit calc() size") {
    using namespace toy;
    auto doc = html::TreeBuilder(R"HTML(<html><head><style>
      #p { width: calc(50% - 20px); margin-left: calc(10% + 2em); }
      #c { width: inherit; margin-left: inherit; }
    </style></head><body><div id="p"><div id="c">x</div></div></body></html>)HTML")
                   .parse();
    style::StyleContext ctx;
    ctx.viewport_width = 400;
    ctx.viewport_height = 300;
    auto st = style::build_style_tree(doc, {}, ctx);
    dom::NodeId cid{};
    for (dom::NodeId n : doc.descendants(doc.root())) {
        if (doc.get_attribute(n, "id").value_or("") == "c") cid = n;
    }
    const auto& cs = st[st.style_node_for(cid)].style;
    CHECK_NEAR(cs.width.resolve(400.0, -1.0), 180.0, 1e-6);
    CHECK_NEAR(cs.margin.left.resolve(400.0, -1.0), 72.0, 1e-6);  // 10% of 400 + 2*16px
}

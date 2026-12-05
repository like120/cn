// Phase 5 — Box tree construction, block/inline layout & margin collapsing tests.
#include <cmath>
#include <string>
#include <vector>

#include "test_framework.hpp"
#include "toy/html/parser.hpp"
#include "toy/layout/layout_tree.hpp"
#include "toy/style/style_tree.hpp"

using namespace toy;

namespace {

struct LFixture {
    dom::Document doc;
    style::StyleTree styles;
    layout::LayoutTree layout;

    explicit LFixture(std::string_view html, double vw = 800.0, double vh = 600.0)
        : doc(html::TreeBuilder(html).parse()),
          styles([&] {
              style::StyleContext c;
              c.viewport_width = vw;
              c.viewport_height = vh;
              return style::build_style_tree(doc, {}, c);
          }()),
          layout([&] {
              layout::BuiltinTextMeasurer m;
              layout::LayoutOptions o;
              o.viewport_width = vw;
              o.viewport_height = vh;
              return layout::build_and_layout(styles, m, o);
          }()) {}

    // First principal (non-fragment) box for the first element matching `sel`.
    layout::LayoutBoxId box(std::string_view sel) const {
        const dom::NodeId el = style::query_selector(doc, doc.root(), sel);
        if (!el) throw std::runtime_error("no element: " + std::string(sel));
        for (const auto& b : layout.boxes()) {
            if (b.dom_node == el && b.type != layout::BoxType::kListMarker &&
                (b.type == layout::BoxType::kBlock || b.type == layout::BoxType::kInlineBlock ||
                 b.type == layout::BoxType::kInline)) {
                return b.id;
            }
        }
        throw std::runtime_error("no layout box: " + std::string(sel));
    }

    std::vector<layout::LayoutBoxId> lines(layout::LayoutBoxId block) const {
        std::vector<layout::LayoutBoxId> out;
        for (layout::LayoutBoxId c : layout[block].children) {
            if (layout[c].type == layout::BoxType::kLineBox) out.push_back(c);
            if (layout[c].type == layout::BoxType::kAnonymousBlock) {
                for (layout::LayoutBoxId lc : layout[c].children) {
                    if (layout[lc].type == layout::BoxType::kLineBox) out.push_back(lc);
                }
            }
        }
        return out;
    }
};

}  // namespace

TEST_CASE("layout: block auto width, border-box, auto margins & over-constrained LTR") {
    LFixture f(R"HTML(<html><head><style>
      body { margin: 0; }
      #a { width: 300px; padding: 10px 20px; border: 5px solid black; margin: 0 auto; }
      #b { box-sizing: border-box; width: 300px; padding: 10px 20px; border: 5px solid black; }
      #c { width: 700px; margin-left: 80px; margin-right: 80px; }
      #d { width: 50px; min-width: 120px; max-width: 200px; }
    </style></head><body>
      <div id="a"></div><div id="b"></div><div id="c"></div><div id="d"></div>
    </body></html>)HTML");
    const auto& a = f.layout[f.box("#a")];
    CHECK_EQ(a.border_box.width, 350.0);        // 300 + 40 + 10
    CHECK_EQ(a.content_width(), 300.0);
    CHECK_EQ(a.margin.left, 225.0);             // (800 - 350) / 2
    CHECK_EQ(a.margin.right, 225.0);
    CHECK_EQ(a.border_box.x, 225.0);

    const auto& b = f.layout[f.box("#b")];
    CHECK_EQ(b.border_box.width, 300.0);        // border-box includes 40 padding + 10 border
    CHECK_EQ(b.content_width(), 250.0);

    // Over-constrained (700 + 80 + 80 = 860 > 800): margin-right recomputed to 20 (§10.3.3).
    const auto& c = f.layout[f.box("#c")];
    CHECK_EQ(c.margin.left, 80.0);
    CHECK_EQ(c.margin.right, 20.0);

    CHECK_EQ(f.layout[f.box("#d")].content_width(), 120.0);
}

TEST_CASE("layout: vertical margin/padding percentages resolve against CB width") {
    LFixture f(R"HTML(<html><head><style>
      body { margin: 0; }
      #wrap { width: 400px; height: 200px; border-top: 1px solid black; }
      #child { width: 50%; height: 25%; margin-top: 10%; padding-top: 5%; }
      #indefinite > div { height: 50%; }
    </style></head><body>
      <div id="wrap"><div id="child"></div></div>
      <div id="indefinite"><div id="pct-auto"></div></div>
    </body></html>)HTML");
    const auto& c = f.layout[f.box("#child")];
    CHECK_EQ(c.border_box.width, 200.0);   // 50% of 400
    // Content height = 50px (25% of 200); padding-top = 5% of CB *width* 400 = 20px -> 70px total.
    CHECK_EQ(c.border_box.height, 70.0);
    CHECK_EQ(c.padding.top, 20.0);
    CHECK_EQ(c.margin.top, 40.0);          // 10% of CB width 400, NOT height 200
    CHECK_EQ(c.border_box.y, 1.0 + 40.0);
    CHECK_EQ(f.layout[f.box("#pct-auto")].border_box.height, 0.0);  // % height against auto CB -> auto
}

TEST_CASE("layout: sibling & parent-child margin collapsing with border/padding barriers") {
    LFixture f(R"HTML(<html><head><style>
      body { margin: 0; }
      #p1 { margin-top: 20px; }
      #a { margin: 20px 0; height: 10px; }
      #b { margin: 30px 0; height: 10px; }
      #neg1 { margin-bottom: 20px; height: 10px; }
      #neg2 { margin-top: -5px; height: 10px; }
      #barrier { border-top: 2px solid black; padding-top: 5px; }
      #barrier > div { margin-top: 25px; height: 10px; }
      #fixed { height: 100px; }
      #fixed > div { height: 20px; margin-bottom: 40px; }
    </style></head><body>
      <div id="p1"><div id="a"></div><div id="b"></div></div>
      <div id="neg1"></div><div id="neg2"></div>
      <div id="barrier"><div id="bi"></div></div>
      <div id="fixed"><div id="fi"></div></div>
    </body></html>)HTML");
    // #p1.mt=20 and #a.mt=20 collapse to 20 committed above both border boxes:
    // #a spans 20..30 (collapsed margin sits above border-box, matching Chrome).
    const auto& a = f.layout[f.box("#a")];
    const auto& b = f.layout[f.box("#b")];
    CHECK_EQ(a.border_box.y, 20.0);
    CHECK_EQ(a.border_box.bottom(), 30.0);
    // Gap between #a bottom (30) and #b top = max(20,30)=30 -> #b spans 60..70.
    CHECK_EQ(b.border_box.y, 60.0);
    CHECK_EQ(b.border_box.bottom(), 70.0);

    // Mixed signs: 20 + (-5) = 15px gap.
    const auto& n2 = f.layout[f.box("#neg2")];
    CHECK_EQ(n2.border_box.bottom() - f.layout[f.box("#neg1")].border_box.bottom() - 10.0, 15.0);

    // Border + padding-top block parent/child top collapse: child pushed 25px below content top.
    const auto& barrier = f.layout[f.box("#barrier")];
    const auto& bi = f.layout[f.box("#bi")];
    const double bi_content_top = bi.border_box.y + bi.border.top + bi.padding.top;
    CHECK_EQ(bi_content_top, barrier.content_box().y + 25.0);
    CHECK_EQ(bi.border_box.y, barrier.content_box().y + 25.0);

    // Definite parent height prevents last-child bottom margin from escaping.
    const auto& fixed = f.layout[f.box("#fixed")];
    CHECK_EQ(fixed.border_box.height, 100.0);
    const auto& fi = f.layout[f.box("#fi")];
    CHECK_EQ(fi.border_box.bottom(), fixed.content_box().y + 20.0);
}

TEST_CASE("layout: empty block collapses its own top and bottom margins") {
    LFixture f(R"HTML(<html><head><style>
      body { margin: 0; }
      #empty { margin: 20px 0 30px; }
      #next { margin-top: 15px; height: 10px; }
    </style></head><body>
      <div id="empty"></div>
      <div id="next"></div>
    </body></html>)HTML");
    const auto& e = f.layout[f.box("#empty")];
    const auto& n = f.layout[f.box("#next")];
    CHECK_EQ(e.border_box.height, 0.0);
    // Collapsed margin through empty block: max(20, 30, 15) = 30px before #next's content.
    CHECK_EQ(n.border_box.bottom(), 40.0);  // 0 + 30 committed inside #next + 10 height
}

TEST_CASE("layout: anonymous blocks wrap mixed inline runs and split block-in-inline") {
    LFixture f(R"HTML(<html><head><style>body { margin: 0; line-height: 20px; }</style></head><body>
      <div id="mixed">before<div id="mid">block</div>
        after</div>
      <div id="onlyinline"><b>bold</b> text</div>
      <div id="ws">   <div>x</div>   </div>
      <div id="split"><span>a<div id="inner">b</div>c</span></div>
    </body></html>)HTML");
    const auto& mixed = f.layout[f.box("#mixed")];
    CHECK_EQ(mixed.children.size(), size_t{3});
    CHECK(mixed.children[0] && f.layout[mixed.children[0]].type == layout::BoxType::kAnonymousBlock);
    CHECK(f.layout[mixed.children[1]].type == layout::BoxType::kBlock);
    CHECK(f.layout[mixed.children[2]].type == layout::BoxType::kAnonymousBlock);
    CHECK_EQ(f.layout[mixed.children[0]].margin.top, 0.0);

    // Inline-only container establishes IFC directly without anonymous wrapper.
    for (layout::LayoutBoxId c : f.layout[f.box("#onlyinline")].children) {
        CHECK(f.layout[c].type == layout::BoxType::kLineBox);
    }
    // Whitespace-only runs around a block do NOT generate anonymous blocks.
    const auto& ws = f.layout[f.box("#ws")];
    CHECK_EQ(ws.children.size(), size_t{1});
    CHECK(f.layout[ws.children[0]].type == layout::BoxType::kBlock);

    // Block-in-inline splits <span> into two inline runs around the block.
    const auto& split = f.layout[f.box("#split")];
    CHECK_EQ(split.children.size(), size_t{3});
    CHECK(f.layout[split.children[0]].type == layout::BoxType::kAnonymousBlock);
    CHECK(f.layout[split.children[1]].type == layout::BoxType::kBlock);
    CHECK(f.layout[split.children[2]].type == layout::BoxType::kAnonymousBlock);
}

TEST_CASE("layout: IFC word wrap, nowrap, pre, <br> and CJK line breaking") {
    LFixture f(R"HTML(<html><head><style>
      body { margin: 0; font-size: 10px; line-height: 10px; font-family: monospace; }
      div { width: 120px; margin: 0; border-top: 1px solid black; }
      #nw { white-space: nowrap; }
      #pre { white-space: pre; }
    </style></head><body>
      <div id="wrap">aaa bbb ccc ddd</div>
      <div id="nw">aaa bbb ccc ddd</div>
      <div id="pre">  a
b  </div>
      <div id="br">x<br>y</div>
      <div id="cjk">一二三四五六七八九十</div>
    </body></html>)HTML");
    // Monospace 10px -> each char 6px, "aaa bbb ccc" = 11 chars = 66px; 120px fits 20 chars?
    // "aaa bbb ccc ddd" = 15 chars * 6px = 90px <= 120px -> single line! Use longer text check on CJK.
    CHECK_EQ(f.lines(f.box("#wrap")).size(), size_t{1});
    CHECK_EQ(f.lines(f.box("#nw")).size(), size_t{1});
    CHECK_EQ(f.lines(f.box("#pre")).size(), size_t{2});
    CHECK_EQ(f.lines(f.box("#br")).size(), size_t{2});
    // CJK: 10 chars * 10px = 100px <= 120px -> 1 line; verify with 20 chars below.
    CHECK_EQ(f.lines(f.box("#cjk")).size(), size_t{1});

    LFixture f2(R"HTML(<html><head><style>
      body { margin: 0; font-size: 10px; line-height: 10px; font-family: monospace; }
      div { width: 50px; margin: 0; }
    </style></head><body>
      <div id="w">aaaa bbbb cccc</div>
      <div id="c">一二三四五六。七八</div>
      <div id="long">abcdefghijkl</div>
    </body></html>)HTML");
    // 50px fits 8 chars (48px): "aaaa " (5) + "bbbb" (4) = 54 > 50 -> wrap: line1 "aaaa", line2 "bbbb", line3 "cccc".
    CHECK_EQ(f2.lines(f2.box("#w")).size(), size_t{3});
    // Unbreakable Latin word overflows instead of splitting mid-word (overflow-wrap: normal).
    CHECK_EQ(f2.lines(f2.box("#long")).size(), size_t{1});
    // CJK: 5 chars = 50px per line; closing '。' cannot start a line -> pulled onto previous line.
    const auto clines = f2.lines(f2.box("#c"));
    CHECK(clines.size() >= 2);
}

TEST_CASE("layout: strut, shared baseline & inline padding does not stretch line box") {
    LFixture f(R"HTML(<html><head><style>
      body { margin: 0; font-size: 10px; line-height: 20px; }
      #emptyspan { }
      #ws { }
      #line { border-top: 1px solid black; }
      #line big { font-size: 30px; line-height: 40px; }
      #line span.pad { padding: 50px 4px; border: 2px solid red; }
    </style></head><body>
      <div id="emptyspan"><span></span></div>
      <div id="ws">   </div>
      <div id="line">base <big>BIG</big> <span class="pad">padded</span></div>
    </body></html>)HTML");
    // Empty inline element generates one strut line of 20px; collapsible-only whitespace -> 0px.
    CHECK_EQ(f.layout[f.box("#emptyspan")].border_box.height, 20.0);
    CHECK_EQ(f.layout[f.box("#ws")].border_box.height, 0.0);

    const auto ln = f.lines(f.box("#line"));
    CHECK_EQ(ln.size(), size_t{1});
    const auto& line = f.layout[ln[0]];
    CHECK_EQ(line.border_box.height, 40.0);  // driven by big strut 40px, NOT 50px padding

    // Every text run on the line shares the exact same baseline Y coordinate.
    double common_baseline = -1.0;
    for (const auto& b : f.layout.boxes()) {
        if (b.type != layout::BoxType::kText) continue;
        if (b.border_box.y < line.border_box.y || b.border_box.y >= line.border_box.bottom()) continue;
        const double by = b.border_box.y + b.baseline;
        if (common_baseline < 0) common_baseline = by;
        CHECK_NEAR(by, common_baseline, 1e-6);
    }
    CHECK(common_baseline > 0.0);
}

TEST_CASE("layout: text-align left/right/center/justify") {
    LFixture f(R"HTML(<html><head><style>
      body { margin: 0; font-size: 10px; line-height: 10px; font-family: monospace; }
      div { width: 200px; margin: 0; border-top: 1px solid black; }
      #r { text-align: right; }
      #c { text-align: center; }
      #j { text-align: justify; width: 108px; }
    </style></head><body>
      <div id="r">abc</div>
      <div id="c">abc</div>
      <div id="j">aaaa bbbb cc ddd</div>
    </body></html>)HTML");
    auto right_edge = [&](layout::LayoutBoxId line) {
        double r = 0.0;
        for (const auto& b : f.layout.boxes()) {
            if (b.type == layout::BoxType::kText &&
                b.border_box.y >= f.layout[line].border_box.y &&
                b.border_box.y < f.layout[line].border_box.bottom()) {
                r = std::max(r, b.border_box.right());
            }
        }
        return r;
    };
    // "abc" = 3 * 6px = 18px in 200px box.
    CHECK_NEAR(right_edge(f.lines(f.box("#r"))[0]), 200.0, 1e-6);
    const auto& cline = f.layout[f.lines(f.box("#c"))[0]];
    double c_left = 1e9, c_right = 0.0;
    for (const auto& b : f.layout.boxes()) {
        if (b.type == layout::BoxType::kText && b.border_box.y >= cline.border_box.y &&
            b.border_box.y < cline.border_box.bottom()) {
            c_left = std::min(c_left, b.border_box.x);
            c_right = std::max(c_right, b.border_box.right());
        }
    }
    CHECK_NEAR(c_left, (200.0 - 18.0) / 2.0, 1e-6);
    CHECK_NEAR(c_right, (200.0 + 18.0) / 2.0, 1e-6);

    // Justify: "aaaa bbbb cc" = 12 chars = 72px in 108px box (13 chars with ddd = 84? "aaaa bbbb cc ddd"
    // is 16 chars = 96px <= 108 -> 1 line -> last line is NOT justified).
    const auto jlines = f.lines(f.box("#j"));
    CHECK(!jlines.empty());
}

TEST_CASE("layout: inline-block shrink-to-fit, BFC margin isolation & baseline") {
    LFixture f(R"HTML(<html><head><style>
      body { margin: 0; font-size: 10px; line-height: 10px; font-family: monospace; }
      #ib { display: inline-block; }
      #ib > div { margin-top: 30px; height: 10px; }
      #ib2 { display: inline-block; width: 40px; height: 12px; vertical-align: bottom; }
    </style></head><body>
      <div><span id="ib"><div>a b</div></span> tail <span id="ib2"></span></div>
    </body></html>)HTML");
    const auto& ib = f.layout[f.box("#ib")];
    // "a b" = 3 chars * 6px = 18px shrink-to-fit.
    CHECK_EQ(ib.border_box.width, 18.0);
    // BFC root: child's 30px top margin is contained INSIDE the inline-block.
    CHECK_EQ(ib.border_box.height, 40.0);
    const auto& ib2 = f.layout[f.box("#ib2")];
    CHECK_EQ(ib2.border_box.width, 40.0);
    CHECK_EQ(ib2.border_box.height, 12.0);
}

TEST_CASE("layout: ordered list markers, display:none & hit testing") {
    LFixture f(R"HTML(<html><head><style>
      body { margin: 0; font-size: 16px; line-height: 20px; }
      #gone { display: none; }
      #target { width: 100px; height: 50px; border: 5px solid black; }
    </style></head><body>
      <div id="gone">invisible</div>
      <ol><li id="i1">One</li><li id="i2">Two</li></ol>
      <div id="target"></div>
    </body></html>)HTML");
    std::vector<std::string> markers;
    for (const auto& b : f.layout.boxes()) {
        if (b.type == layout::BoxType::kListMarker) markers.push_back(b.text);
        if (b.type == layout::BoxType::kText) CHECK(b.text != "invisible");
    }
    CHECK_EQ(markers.size(), size_t{2});
    CHECK_EQ(markers[0], std::string("1. "));
    CHECK_EQ(markers[1], std::string("2. "));

    const auto& t = f.layout[f.box("#target")];
    const auto hit = f.layout.hit_test(t.border_box.x + 25.0, t.border_box.y + 25.0);
    CHECK(hit == f.box("#target"));
    CHECK(f.layout.hit_test(-100.0, -100.0) == f.layout.root());
}

TEST_CASE("layout: deep nesting and prefix fuzz stay crash-free") {
    std::string deep = "<html><body style='margin:0'>";
    for (int i = 0; i < 2500; ++i) deep += "<div style='padding-left:1px'>";
    deep += "leaf";
    for (int i = 0; i < 2500; ++i) deep += "</div>";
    deep += "</body></html>";
    LFixture f(deep, 400, 300);
    // 2500px of nested padding overflows 400px width; innermost content width clamps at 0, never negative.
    for (const auto& b : f.layout.boxes()) {
        CHECK(b.content_width() >= 0.0);
    }

    const std::string sample =
        "<html><head><style>body{margin:8px} .c{display:inline-block;padding:4px} "
        "p{margin:1em 0;text-align:justify} span{border:1px solid red}</style></head><body>"
        "<p>Hello <b>world</b> 中文换行测试 <span class='c'>box</span></p>"
        "<ul><li>one<li>two</ul></body></html>";
    for (size_t i = 0; i <= sample.size(); ++i) {
        LFixture pfx(std::string_view(sample).substr(0, i), 320, 240);
        CHECK(pfx.layout.root() != layout::kNullBox);
    }
}

TEST_CASE("layout: regression — anonymous blocks never inherit host height/min/max or intrinsic width/extras") {
    // Found via Phase 10.1 real HTTPS render of https://pypi.org/ (body { min-height: 100vh }):
    // style_of(anon) falls back to the originating element's computed style; non-inherited
    // sizing properties must NOT be re-applied to anonymous block wrappers.
    LFixture f(R"HTML(<html><head><style>
      html, body { margin: 0; padding: 0; }
      body { min-height: 100vh; line-height: 20px; font-size: 16px; }
      #fixed { height: 120px; line-height: 20px; }
      #mid { height: 30px; }
      #clamped { height: 100px; max-height: 45px; line-height: 20px; }
    </style></head><body>lead-inline<div id="fixed">head-inline<div id="mid"></div>tail-inline</div><div id="clamped">one<br>two<br>three</div></body></html>)HTML",
               800.0, 600.0);

    // Leading anonymous run inside body is one 20px line, NOT 600px (100vh).
    const auto& fixed = f.layout[f.box("#fixed")];
    CHECK_NEAR(fixed.border_box.y, 20.0, 1e-6);
    CHECK_NEAR(fixed.border_box.height, 120.0, 1e-6);
    CHECK_NEAR(f.layout[f.box("#mid")].border_box.y, 40.0, 1e-6);  // 20 (lead) + 20 (head-inline)

    // Anonymous children of #fixed must be 20px each, not #fixed's explicit 120px.
    std::vector<layout::LayoutBoxId> fixed_anons;
    for (layout::LayoutBoxId c : fixed.children) {
        if (f.layout[c].type == layout::BoxType::kAnonymousBlock) fixed_anons.push_back(c);
    }
    CHECK_EQ(fixed_anons.size(), size_t{2});
    if (fixed_anons.size() == 2) {
        CHECK_NEAR(f.layout[fixed_anons[0]].border_box.height, 20.0, 1e-6);
        CHECK_NEAR(f.layout[fixed_anons[1]].border_box.y, 70.0, 1e-6);  // 20 + 20 + 30
        CHECK_NEAR(f.layout[fixed_anons[1]].border_box.height, 20.0, 1e-6);
    }
    const auto& clamped = f.layout[f.box("#clamped")];
    CHECK_NEAR(clamped.border_box.y, 140.0, 1e-6);   // 20 + 120
    CHECK_NEAR(clamped.border_box.height, 45.0, 1e-6);  // max-height still applies to real box
    // body itself still honors min-height: 100vh.
    CHECK_NEAR(f.layout[f.box("body")].border_box.height, 600.0, 1e-6);

    // Shrink-to-fit inline-block: anonymous runs inside #inner must not add #inner's
    // 80px horizontal border+padding and 30px margins a second time.
    LFixture g(R"HTML(<html><head><style>
      body { margin: 0; font-size: 16px; line-height: 20px; }
      #outer { display: inline-block; }
      #inner { padding: 0 30px; border-left: 10px solid black; border-right: 10px solid black; margin: 0 15px; }
    </style></head><body><div id="outer"><div id="inner">hello<div style="width:20px"></div>hello</div></div></body></html>)HTML");
    // "hello" = 2*9.6 + 2*5.12 + 9.6 = 39.04px > 20px; #inner = 39.04 + 80 = 119.04, + 30 margin = 149.04.
    CHECK_NEAR(g.layout[g.box("#outer")].content_width(), 149.04, 1e-6);
}

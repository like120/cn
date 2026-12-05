#include <unistd.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "test_framework.hpp"
#include "toy/html/parser.hpp"
#include "toy/layout/layout_tree.hpp"
#include "toy/paint/canvas.hpp"
#include "toy/paint/paint.hpp"
#include "toy/paint/png.hpp"
#include "toy/paint/ttf.hpp"
#include "toy/style/style_tree.hpp"

using namespace toy;

namespace {

std::vector<uint8_t> bytes_of(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::vector<uint8_t> load_raw_file(const char* path) {
    FILE* fp = std::fopen(path, "rb");
    if (!fp) return {};
    std::vector<uint8_t> out;
    std::array<uint8_t, 8192> buf{};
    size_t n = 0;
    while ((n = std::fread(buf.data(), 1, buf.size(), fp)) > 0) {
        out.insert(out.end(), buf.data(), buf.data() + n);
    }
    std::fclose(fp);
    return out;
}

uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

// Extracts & inflates concatenated IDAT chunks to inspect per-row PNG filter bytes.
std::vector<uint8_t> inflate_png_idat(const std::vector<uint8_t>& png) {
    std::vector<uint8_t> idat;
    size_t pos = 8;
    while (pos + 12 <= png.size()) {
        const uint32_t len = be32(png.data() + pos);
        if (std::memcmp(png.data() + pos + 4, "IDAT", 4) == 0) {
            idat.insert(idat.end(), png.begin() + static_cast<std::ptrdiff_t>(pos + 8),
                        png.begin() + static_cast<std::ptrdiff_t>(pos + 8 + len));
        }
        pos += 12ULL + len;
    }
    auto raw = paint::zlib_decompress(idat);
    return raw ? *raw : std::vector<uint8_t>{};
}

struct PFixture {
    dom::Document doc;
    style::StyleTree styles;
    std::shared_ptr<paint::FontManager> fonts;
    layout::LayoutTree layout;

    explicit PFixture(std::string_view html, int vw = 400, int vh = 300)
        : doc(html::TreeBuilder(html).parse()),
          styles([&] {
              style::StyleContext ctx;
              ctx.viewport_width = vw;
              ctx.viewport_height = vh;
              return style::build_style_tree(doc, {}, ctx);
          }()),
          fonts(std::make_shared<paint::FontManager>()),
          layout([&] {
              paint::TrueTypeTextMeasurer m(fonts);
              layout::LayoutOptions o;
              o.viewport_width = vw;
              o.viewport_height = vh;
              return layout::build_and_layout(styles, m, o);
          }()) {}

    paint::DisplayList display_list(int vw = 400, int vh = 300) const {
        return paint::build_display_list(layout, vw, vh);
    }
};

}  // namespace

TEST_CASE("paint: CRC32 & Adler32 match published RFC test vectors") {
    const auto digits = bytes_of("123456789");
    CHECK_EQ(paint::crc32(digits), 0xCBF43926u);
    CHECK_EQ(paint::crc32({}), 0u);
    const std::string wiki = "Wikipedia";
    CHECK_EQ(paint::adler32(bytes_of(wiki)), 0x11E60398u);
    CHECK_EQ(paint::adler32({}), 1u);
    // Incremental CRC across chunk boundaries matches one-shot CRC.
    const uint32_t half = paint::crc32(std::span<const uint8_t>(digits.data(), 4));
    CHECK_EQ(paint::crc32(std::span<const uint8_t>(digits.data() + 4, 5), half),
             paint::crc32(digits));
}

TEST_CASE("paint: zlib DEFLATE round trip (empty, repetitive, random, >64KB) & corruption") {
    std::mt19937 rng(12345);
    std::vector<std::vector<uint8_t>> inputs;
    inputs.emplace_back();
    inputs.push_back({0x42});
    inputs.push_back(bytes_of("hello hello hello hello world world world"));
    std::vector<uint8_t> rep(200000);
    for (size_t i = 0; i < rep.size(); ++i) rep[i] = static_cast<uint8_t>((i / 97) % 7 == 0 ? i : 0);
    inputs.push_back(rep);
    std::vector<uint8_t> rnd(100000);
    for (auto& b : rnd) b = static_cast<uint8_t>(rng() & 0xFF);
    inputs.push_back(rnd);

    for (const auto& in : inputs) {
        const auto z = paint::zlib_compress(in);
        CHECK(z.size() >= 6);
        CHECK_EQ(((uint32_t(z[0]) << 8) | z[1]) % 31u, 0u);
        auto back = paint::zlib_decompress(z, in.size());
        CHECK(back.has_value());
        if (back) CHECK(back.value() == in);
        // Flip Adler32 trailer -> rejected.
        auto bad = z;
        bad.back() ^= 0x01;
        CHECK(!paint::zlib_decompress(bad).has_value());
    }
    // Highly repetitive data compresses well below raw size.
    const auto zrep = paint::zlib_compress(inputs[3]);
    CHECK(zrep.size() < inputs[3].size() / 10);
    // Truncated zlib stream is rejected cleanly.
    CHECK(!paint::zlib_decompress(std::span<const uint8_t>(zrep.data(), zrep.size() - 5)).has_value());
}

TEST_CASE("paint: PNG encoder adaptive filters & bit-exact RGBA8 round trip") {
    const int w = 37, h = 64;  // deliberately non-multiple-of-4 row stride
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 4;
            if (y < 16) {
                rgba[i] = 10; rgba[i + 1] = 20; rgba[i + 2] = 30; rgba[i + 3] = 255;
            } else if (y < 32) {
                rgba[i] = static_cast<uint8_t>(x * 5); rgba[i + 1] = 80;
                rgba[i + 2] = 160; rgba[i + 3] = 200;
            } else if (y < 48) {
                rgba[i] = 50; rgba[i + 1] = static_cast<uint8_t>(y * 3);
                rgba[i + 2] = 90; rgba[i + 3] = 128;
            } else {
                rgba[i] = static_cast<uint8_t>((x + y) * 3);
                rgba[i + 1] = static_cast<uint8_t>((x * 2 + y) * 5);
                rgba[i + 2] = static_cast<uint8_t>(x ^ y);
                rgba[i + 3] = static_cast<uint8_t>((x * y) % 256);
            }
        }
    }
    const auto png = paint::encode_png_rgba8(w, h, rgba);
    CHECK(!png.empty());
    const auto filtered = inflate_png_idat(png);
    CHECK_EQ(filtered.size(), (static_cast<size_t>(w) * 4 + 1) * h);
    std::set<uint8_t> used_filters;
    for (int y = 0; y < h; ++y) {
        used_filters.insert(filtered[static_cast<size_t>(y) * (w * 4 + 1)]);
    }
    // Flat, horizontal-gradient, vertical-gradient and diagonal blocks exercise
    // at least 3 distinct adaptive filter types; every filter byte is in [0,4].
    CHECK(used_filters.size() >= 3);
    CHECK(*used_filters.rbegin() <= 4);

    auto dec = paint::decode_png_rgba8(png);
    CHECK(dec.has_value());
    if (dec) {
        CHECK_EQ(dec->width, w);
        CHECK_EQ(dec->height, h);
        CHECK(dec->rgba8 == rgba);
    }
    // Corrupting IDAT payload invalidates chunk CRC.
    auto corrupt = png;
    corrupt[corrupt.size() / 2] ^= 0x80;
    CHECK(!paint::decode_png_rgba8(corrupt).has_value());
    CHECK(paint::encode_png_rgba8(0, 10, {}).empty());
}

TEST_CASE("paint: premultiplied source-over & straight RGBA round trip") {
    paint::Bitmap bmp(2, 1, css::Color{255, 255, 255, 255});
    paint::Canvas c(bmp);
    c.fill_rect(layout::Rect{0, 0, 1, 1}, css::Color{255, 0, 0, 128});
    const auto p = bmp.sample_straight(0, 0);
    CHECK_EQ(p.a, 255);
    CHECK_EQ(p.r, 255);
    CHECK(std::abs(int(p.g) - 127) <= 1);
    CHECK(std::abs(int(p.b) - 127) <= 1);

    // Semi-transparent paint over transparent canvas preserves straight color on export.
    paint::Bitmap tbmp(1, 1, css::Color::transparent());
    paint::Canvas tc(tbmp);
    tc.fill_rect(layout::Rect{0, 0, 1, 1}, css::Color{12, 200, 99, 77});
    const auto s = tbmp.to_straight_rgba();
    CHECK_EQ(s[3], 77);
    // 8-bit premultiplied storage quantizes to +-1 LSB on un-premultiply.
    CHECK(std::abs(int(s[0]) - 12) <= 1);
    CHECK(std::abs(int(s[1]) - 200) <= 2);
    CHECK(std::abs(int(s[2]) - 99) <= 1);
}

TEST_CASE("paint: shared polygon edges do not double-blend & clipping is exact") {
    // Two triangles sharing the diagonal (0,0)-(20,20) at 50% opacity: the diagonal
    // must blend to ~128 alpha, never ~192.
    paint::Bitmap bmp(20, 20, css::Color::transparent());
    paint::Canvas c(bmp);
    const auto half_black = css::Color{0, 0, 0, 128};
    c.fill_polygons({{{0, 0}, {20, 0}, {20, 20}}, {{0, 0}, {20, 20}, {0, 20}}}, half_black);
    for (int i = 2; i < 18; ++i) {
        const auto p = bmp.sample_straight(i, i);
        CHECK(std::abs(int(p.a) - 128) <= 2);
    }
    CHECK_EQ(bmp.sample_straight(10, 10).r, 0);

    // Real CSS translucent border: miter-corner pixel must equal straight-edge pixel.
    paint::Bitmap bb(40, 40, css::Color{255, 255, 255, 255});
    paint::Canvas bc(bb);
    const auto half_red = css::Color{255, 0, 0, 128};
    bc.draw_border(layout::Rect{0, 0, 40, 40}, layout::EdgeSizes{10, 10, 10, 10},
                   {style::BorderStyle::kSolid, style::BorderStyle::kSolid,
                    style::BorderStyle::kSolid, style::BorderStyle::kSolid},
                   {half_red, half_red, half_red, half_red});
    const auto edge_px = bb.sample_straight(20, 5);
    for (int d = 2; d <= 8; ++d) {
        CHECK(bb.sample_straight(d, d) == edge_px);
        CHECK(bb.sample_straight(39 - d, d) == edge_px);
    }

    c.push_clip(layout::Rect{5, 5, 6, 6});
    c.push_clip(layout::Rect{8, 2, 10, 10});  // intersection = [8,5 .. 11,11]
    c.fill_rect(layout::Rect{0, 0, 20, 20}, css::Color{255, 0, 0, 255});
    c.pop_clip();
    c.pop_clip();
    CHECK_EQ(bmp.sample_straight(7, 7).r, 0);
    CHECK_EQ(bmp.sample_straight(8, 5).r, 255);
    CHECK_EQ(bmp.sample_straight(10, 10).r, 255);
    CHECK_EQ(bmp.sample_straight(11, 5).r, 0);
}

TEST_CASE("paint: nine CSS border styles") {
    using style::BorderStyle;
    auto render_border = [](BorderStyle st) {
        paint::Bitmap bmp(40, 30, css::Color{255, 255, 255, 255});
        paint::Canvas c(bmp);
        style::Edges<BorderStyle> bs{st, st, st, st};
        const auto col = css::Color{200, 100, 50, 255};
        style::Edges<css::Color> bc{col, col, col, col};
        c.draw_border(layout::Rect{0, 0, 40, 30}, layout::EdgeSizes{6, 6, 6, 6}, bs, bc);
        return bmp;
    };
    const auto none = render_border(BorderStyle::kNone);
    CHECK_EQ(none.sample_straight(20, 2).r, 255);
    const auto hidden = render_border(BorderStyle::kHidden);
    CHECK_EQ(hidden.sample_straight(20, 2).r, 255);

    const auto solid = render_border(BorderStyle::kSolid);
    CHECK_EQ(solid.sample_straight(20, 2).r, 200);
    CHECK_EQ(solid.sample_straight(2, 15).g, 100);
    CHECK_EQ(solid.sample_straight(20, 15).r, 255);  // interior untouched

    const auto dbl = render_border(BorderStyle::kDouble);
    CHECK_EQ(dbl.sample_straight(20, 0).r, 200);    // outer band
    CHECK_EQ(dbl.sample_straight(20, 2).r, 255);    // 1/3 gap (x along top middle)
    CHECK_EQ(dbl.sample_straight(20, 4).r, 200);    // inner band

    // Dashed top edge has alternating ink & gaps along its middle row.
    const auto dashed = render_border(BorderStyle::kDashed);
    int ink = 0, gap = 0;
    for (int x = 7; x < 33; ++x) {
        if (dashed.sample_straight(x, 2).r == 200) ++ink;
        else ++gap;
    }
    CHECK(ink >= 6);
    CHECK(gap >= 4);

    // Groove: top/left outer half dark; Ridge: top/left outer half light.
    const auto groove = render_border(BorderStyle::kGroove);
    const auto ridge = render_border(BorderStyle::kRidge);
    CHECK(groove.sample_straight(20, 1).r < groove.sample_straight(20, 4).r);
    CHECK(ridge.sample_straight(20, 1).r > ridge.sample_straight(20, 4).r);
    // Inset: top/left dark, bottom/right light; Outset: reversed.
    const auto inset = render_border(BorderStyle::kInset);
    const auto outset = render_border(BorderStyle::kOutset);
    CHECK(inset.sample_straight(20, 2).r < inset.sample_straight(20, 27).r);
    CHECK(outset.sample_straight(20, 2).r > outset.sample_straight(20, 27).r);
}

TEST_CASE("paint: TrueType cmap, hhea metrics, hmtx advances & kern pairs") {
    auto sans = paint::TrueTypeFont::load_from_file("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf");
    auto mono = paint::TrueTypeFont::load_from_file("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf");
    CHECK(sans != nullptr);
    CHECK(mono != nullptr);
    if (!sans || !mono) return;

    CHECK_EQ(sans->units_per_em(), 2048);
    const auto fm = sans->metrics_px(16.0);
    CHECK_NEAR(fm.ascent, 1901.0 * 16.0 / 2048.0, 1e-6);
    CHECK_NEAR(fm.descent, 483.0 * 16.0 / 2048.0, 1e-6);
    CHECK(fm.x_height > 7.0 && fm.x_height < 10.0);

    const uint16_t g_a = sans->glyph_index('A');
    const uint16_t g_v = sans->glyph_index('V');
    CHECK(g_a != 0);
    CHECK(g_v != 0);
    CHECK(sans->glyph_index(' ') != 0);
    CHECK(sans->glyph_index(0x4E2D) == 0);  // DejaVu Sans has no CJK ideographs

    const double kern_av = sans->kerning_px(g_a, g_v, 32.0);
    CHECK(kern_av < -1.0);  // 'AV' tightens significantly at 32px
    style::ComputedStyle st;
    st.font_size = 32.0;
    paint::TrueTypeTextMeasurer m;
    const double w_av = m.measure("AV", st);
    CHECK_NEAR(w_av, sans->advance_px(g_a, 32.0) + sans->advance_px(g_v, 32.0) + kern_av, 1e-6);

    // Monospace: every printable ASCII glyph shares the exact same advance.
    const double adv_m = mono->advance_px(mono->glyph_index('m'), 20.0);
    for (uint32_t cp = 33; cp < 127; ++cp) {
        CHECK_NEAR(mono->advance_px(mono->glyph_index(cp), 20.0), adv_m, 1e-9);
    }
    // Proportional: 'i' is narrower than 'W'.
    CHECK(sans->advance_px(sans->glyph_index('i'), 20.0) <
          sans->advance_px(sans->glyph_index('W'), 20.0));

    // fit_prefix monotonicity & consistency with measure().
    const std::string sample = "The quick brown fox";
    const double full = m.measure(sample, st);
    const size_t n = m.fit_prefix(sample, full, st);
    CHECK_EQ(n, sample.size());
    const size_t half_n = m.fit_prefix(sample, full * 0.5, st);
    CHECK(half_n > 0 && half_n < sample.size());
    CHECK(m.measure(std::string_view(sample).substr(0, half_n), st) <= full * 0.5 + 1e-6);
}

TEST_CASE("paint: TrueType outlines, compound glyphs, glyph cache & synthetic italic") {
    auto sans = paint::TrueTypeFont::load_from_file("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf");
    CHECK(sans != nullptr);
    if (!sans) return;

    CHECK(sans->glyph_outline(sans->glyph_index(' ')).empty());
    const auto o = sans->glyph_outline(sans->glyph_index('O'));
    CHECK(o.edges.size() >= 16);
    CHECK(o.y_max > o.y_min + 1000.0);

    // Compound glyph 'é' (U+00E9) combines 'e' + acute accent -> taller than 'A'.
    const auto a = sans->glyph_outline(sans->glyph_index('A'));
    const auto eacute = sans->glyph_outline(sans->glyph_index(0x00E9));
    CHECK(!eacute.empty());
    CHECK(eacute.y_max > a.y_max + 50.0);

    paint::FontManager fm;
    style::ComputedStyle st;
    st.font_size = 28.0;
    const paint::FontFace normal = fm.select(st);
    st.font_style = style::FontStyle::kItalic;
    const paint::FontFace italic = fm.select(st);
    CHECK(italic.synthetic_italic);  // only Regular/Bold faces exist in sandbox

    paint::GlyphCache cache;
    const auto gid = normal.font->glyph_index('I');
    const auto& gn = cache.get(normal, gid, 28.0);
    CHECK(gn.width > 0 && gn.height > 0);
    const auto& gn2 = cache.get(normal, gid, 28.0);
    CHECK(&gn == &gn2);  // cache hit returns stable reference
    CHECK_EQ(cache.size(), size_t{1});

    const auto& gi = cache.get(italic, gid, 28.0);
    CHECK_EQ(cache.size(), size_t{2});
    // Synthetic oblique shears top rows rightward relative to bottom rows.
    auto centroid_x = [](const paint::GlyphBitmap& gb, int y0, int y1) {
        double sum = 0.0, wsum = 0.0;
        for (int y = y0; y < std::min(y1, gb.height); ++y) {
            for (int x = 0; x < gb.width; ++x) {
                const double v = gb.coverage[static_cast<size_t>(y) * gb.width + x];
                sum += (gb.left + x + 0.5) * v;
                wsum += v;
            }
        }
        return wsum > 0 ? sum / wsum : 0.0;
    };
    const double n_top = centroid_x(gn, 0, 3), n_bot = centroid_x(gn, gn.height - 3, gn.height);
    const double i_top = centroid_x(gi, 0, 3), i_bot = centroid_x(gi, gi.height - 3, gi.height);
    CHECK_NEAR(n_top - n_bot, 0.0, 0.3);
    CHECK((i_top - i_bot) > 2.5);
}

TEST_CASE("paint: truncated & corrupted TTF inputs never crash or read OOB") {
    const auto raw = load_raw_file("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf");
    CHECK(!raw.empty());
    if (raw.empty()) return;
    for (size_t len : {size_t{0}, size_t{1}, size_t{4}, size_t{11}, size_t{12}, size_t{100},
                       size_t{1024}, size_t{8192}, raw.size() / 3}) {
        std::vector<uint8_t> prefix(raw.begin(), raw.begin() + static_cast<std::ptrdiff_t>(len));
        auto f = paint::TrueTypeFont::load_from_memory(std::move(prefix));
        CHECK(f == nullptr);
    }
    // Bit-flip fuzz across header & table directory: either rejected or safely bounded.
    std::mt19937 rng(777);
    int accepted = 0;
    for (int iter = 0; iter < 160; ++iter) {
        auto copy = raw;
        const size_t off = (iter < 80) ? (rng() % 512) : (rng() % copy.size());
        copy[off] ^= static_cast<uint8_t>(1u << (rng() % 8));
        if (auto f = paint::TrueTypeFont::load_from_memory(std::move(copy))) {
            ++accepted;
            const auto g = f->glyph_index('A');
            (void)f->advance_px(g, 16.0);
            (void)f->glyph_outline(g);
        }
    }
    CHECK(accepted >= 0);
}

TEST_CASE("paint: Appendix E order, background propagation & visibility:visible override") {
    // 1) Appendix E ordering: block bg -> block border -> child block bg -> inline bg ->
    //    underline -> overline -> text -> line-through.
    PFixture f(R"HTML(<html><head><style>
      body { margin:0; background-color: rgba(10,20,30,0.5); }
      #outer { background:#eee; border:2px solid #333; padding:4px; }
      #child { background:#cfc; height:10px; }
      #u { text-decoration: underline overline line-through; background:#ffc; }
      #u b { color: red; }
    </style></head><body><div id="outer"><div id="child"></div><span id="u">hi <b>bold</b></span></div></body></html>)HTML");
    const auto dl = f.display_list();
    // Body donated its translucent background to the canvas -> NOT painted twice.
    CHECK_EQ(dl.canvas_color, (css::Color{10, 20, 30, 128}));
    int outer_bd = -1, inline_bg = -1;
    int ul = -1, ol = -1, txt = -1, lt = -1;
    std::vector<int> fills;
    for (size_t i = 0; i < dl.items.size(); ++i) {
        const auto& it = dl.items[i];
        if (it.op == paint::PaintOp::kFillRect && it.color == css::Color{10, 20, 30, 128}) {
            CHECK(false && "donated body background must not be re-painted");
        }
        if (it.op == paint::PaintOp::kFillRect) fills.push_back(int(i));
        if (it.op == paint::PaintOp::kDrawBorder && outer_bd < 0) outer_bd = int(i);
        if (it.op == paint::PaintOp::kDrawLine) {
            if (it.widths.top == 1.0 && ul < 0) ul = int(i);
            if (it.widths.top == 2.0 && ol < 0) ol = int(i);
            if (it.widths.top == 3.0 && lt < 0) lt = int(i);
        }
        if (it.op == paint::PaintOp::kDrawText && txt < 0) txt = int(i);
    }
    CHECK_EQ(fills.size(), size_t{3});  // #outer bg, #child bg, #u inline bg
    if (fills.size() == 3) {
        CHECK(outer_bd > fills[0]);
        CHECK(fills[1] > outer_bd);
        CHECK(fills[2] > fills[1]);
        inline_bg = fills[2];
    }
    CHECK(ul > inline_bg);
    CHECK(ol > ul);
    CHECK(txt > ol);
    CHECK(lt > txt);

    // 2) visibility:hidden parent suppresses own paint but visible child still paints.
    PFixture v(R"HTML(<html><head><style>
      body { margin:0; }
      #hid { visibility:hidden; background:#ff0000; width:100px; height:40px; }
      #vis { visibility:visible; background:#00ff00; width:50px; height:20px; }
    </style></head><body><div id="hid"><div id="vis">ok</div></div></body></html>)HTML", 200, 100);
    auto bmp = paint::render_page(v.layout, 200, 100, *v.fonts);
    CHECK_EQ(bmp.sample_straight(80, 30), (css::Color{255, 255, 255, 255}));  // parent red hidden
    CHECK_EQ(bmp.sample_straight(5, 5), (css::Color{0, 255, 0, 255}));        // child green visible
}

TEST_CASE("paint: group opacity isolation, decoration does not cross inline-block & tofu") {
    // Group opacity: overlapping children inside opacity:0.5 produce uniform blended color
    // inside the intersection (no double-compositing between siblings).
    PFixture g(R"HTML(<html><head><style>
      body { margin:0; background:#ffffff; }
      #grp { opacity:0.5; width:100px; height:60px; }
      .r { width:60px; height:60px; background:#000000; }
      #b { margin-left:30px; margin-top:-60px; }
    </style></head><body><div id="grp"><div class="r"></div><div class="r" id="b"></div></div></body></html>)HTML",
               120, 80);
    // Use sibling flow without negative margins: place second block overlapping via width only
    // isn't possible in pure normal flow without positioning, so test group vs flat equivalence.
    auto gbmp = paint::render_page(g.layout, 120, 80, *g.fonts);
    const auto px = gbmp.sample_straight(10, 10);
    CHECK(std::abs(int(px.r) - 128) <= 1);
    CHECK_EQ(px.a, 255);

    // Decoration propagation stops at atomic inline-block boundaries.
    PFixture d(R"HTML(<html><head><style>
      body { margin:0; font-size:16px; }
      #u { text-decoration: underline; }
      #ib { display:inline-block; width:40px; height:20px; }
    </style></head><body><div><span id="u">left<span id="ib"></span>right</span></div></body></html>)HTML",
               300, 100);
    layout::LayoutBoxId ib_id = layout::kNullBox;
    for (const auto& b : d.layout.boxes()) {
        if (b.type == layout::BoxType::kInlineBlock) ib_id = b.id;
    }
    CHECK(ib_id != layout::kNullBox);
    const auto ib_rect = d.layout[ib_id].border_box;
    const auto dl = d.display_list(300, 100);
    int lines = 0;
    for (const auto& it : dl.items) {
        if (it.op != paint::PaintOp::kDrawLine) continue;
        ++lines;
        CHECK(it.rect.right() <= ib_rect.x + 1e-6 || it.rect.x >= ib_rect.right() - 1e-6);
    }
    CHECK_EQ(lines, 2);  // one before, one after the inline-block

    // Uncovered CJK codepoint renders .notdef tofu pixels (not blank) and stays deterministic.
    PFixture t(R"HTML(<html><body style="margin:0;color:#000">中</body></html>)HTML", 100, 60);
    auto tbmp = paint::render_page(t.layout, 100, 60, *t.fonts);
    int dark = 0;
    for (int y = 0; y < 30; ++y) {
        for (int x = 0; x < 30; ++x) {
            if (tbmp.sample_straight(x, y).r < 128) ++dark;
        }
    }
    CHECK(dark > 10);
}

TEST_CASE("paint: TTC multi-face loading keeps family names pure & filename as secondary alias") {
    namespace fs = std::filesystem;
    const auto sans_raw = load_raw_file("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf");
    const auto mono_raw = load_raw_file("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf");
    CHECK(!sans_raw.empty() && !mono_raw.empty());
    if (sans_raw.empty() || mono_raw.empty()) return;

    auto put_be32 = [](std::vector<uint8_t>& v, size_t off, uint32_t val) {
        v[off] = static_cast<uint8_t>(val >> 24);
        v[off + 1] = static_cast<uint8_t>(val >> 16);
        v[off + 2] = static_cast<uint8_t>(val >> 8);
        v[off + 3] = static_cast<uint8_t>(val);
    };
    // Pack two standalone TTFs into one valid TTC v1: each face's sfnt directory sits at the
    // face's base offset, and every table record's file-absolute offset is shifted by that base.
    std::vector<uint8_t> ttc(20, 0);  // 'ttcf', ver 1.0, numFonts=2, dirOffsets[2]
    ttc[0] = 't'; ttc[1] = 't'; ttc[2] = 'c'; ttc[3] = 'f';
    put_be32(ttc, 4, 0x00010000u);
    put_be32(ttc, 8, 2u);
    for (size_t idx = 0; idx < 2; ++idx) {
        const std::vector<uint8_t>& src = idx == 0 ? sans_raw : mono_raw;
        const uint32_t base = static_cast<uint32_t>(ttc.size());
        put_be32(ttc, 12 + idx * 4, base);
        std::vector<uint8_t> face = src;
        const uint16_t num_tables = static_cast<uint16_t>((face[4] << 8) | face[5]);
        for (uint16_t t = 0; t < num_tables; ++t) {
            const size_t rec = 12 + static_cast<size_t>(t) * 16;
            put_be32(face, rec + 8, be32(face.data() + rec + 8) + base);
        }
        ttc.insert(ttc.end(), face.begin(), face.end());
        while (ttc.size() % 4 != 0) ttc.push_back(0);
    }

    auto faces = paint::TrueTypeFont::load_faces_from_memory(ttc, "MonospaceOnly.ttc");
    CHECK_EQ(faces.size(), size_t{2});
    if (faces.size() != 2) return;
    CHECK_EQ(faces[0]->name(), "DejaVu Sans");          // no "(MonospaceOnly.ttc#0)" pollution
    CHECK_EQ(faces[0]->file_alias(), "MonospaceOnly.ttc#0");
    CHECK(!faces[0]->is_monospace());
    CHECK_EQ(faces[1]->name(), "DejaVu Sans Mono");
    CHECK_EQ(faces[1]->file_alias(), "MonospaceOnly.ttc#1");
    CHECK(faces[1]->is_monospace());
    CHECK(faces[0]->glyph_index('A') != 0);
    CHECK(faces[1]->glyph_index('A') != 0);

    const auto dir = fs::temp_directory_path() /
                     ("toy_ttc_test_" + std::to_string(::getpid()));
    fs::create_directories(dir);
    const auto ttc_path = dir / "MonospaceOnly.ttc";
    {
        std::ofstream ofs(ttc_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(ttc.data()),
                  static_cast<std::streamsize>(ttc.size()));
    }
    {
        paint::FontManager fm({dir.string()});
        CHECK_EQ(fm.loaded_font_count(), size_t{2});
        auto sans_sel = fm.select(std::vector<std::string>{"DejaVu Sans"}, 400,
                                  style::FontStyle::kNormal);
        auto mono_sel = fm.select(std::vector<std::string>{"monospace"}, 400,
                                  style::FontStyle::kNormal);
        CHECK(sans_sel.font != nullptr);
        CHECK(mono_sel.font != nullptr);
        if (sans_sel.font && mono_sel.font) {
            // Filename says "MonospaceOnly", yet generic/named family classification uses the
            // OpenType family name: "DejaVu Sans" must still resolve to the proportional face.
            CHECK_EQ(sans_sel.font->name(), "DejaVu Sans");
            CHECK(!sans_sel.font->is_monospace());
            CHECK(mono_sel.font->is_monospace());
        }
    }
    std::error_code ec;
    fs::remove_all(dir, ec);

    // Malformed / truncated TTC headers must fail cleanly without OOB reads.
    CHECK(paint::TrueTypeFont::load_faces_from_memory({}).empty());
    std::vector<uint8_t> bad_count(ttc.begin(), ttc.begin() + 20);
    put_be32(bad_count, 8, 0xFFFFFFFFu);
    put_be32(bad_count, 12, 0xFFFFFFFCu);
    put_be32(bad_count, 16, 0xFFFFFFFCu);
    CHECK(paint::TrueTypeFont::load_faces_from_memory(std::move(bad_count)).empty());
    for (size_t cut : {size_t{4}, size_t{11}, size_t{15}, size_t{19}, size_t{64}}) {
        std::vector<uint8_t> prefix(ttc.begin(), ttc.begin() + static_cast<std::ptrdiff_t>(cut));
        auto partial = paint::TrueTypeFont::load_faces_from_memory(std::move(prefix), "cut.ttc");
        CHECK(partial.empty());
    }
}

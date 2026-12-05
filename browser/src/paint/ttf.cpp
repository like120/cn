#include "toy/paint/ttf.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <span>

#include "toy/util/string.hpp"

namespace toy::paint {

namespace {

uint8_t rd_u8(std::span<const uint8_t> d, size_t off, uint8_t fallback = 0) {
    return off < d.size() ? d[off] : fallback;
}

int8_t rd_i8(std::span<const uint8_t> d, size_t off) {
    return static_cast<int8_t>(rd_u8(d, off));
}

uint16_t rd_u16(std::span<const uint8_t> d, size_t off, uint16_t fallback = 0) {
    if (off + 2 > d.size()) return fallback;
    return static_cast<uint16_t>((static_cast<uint16_t>(d[off]) << 8) | d[off + 1]);
}

int16_t rd_i16(std::span<const uint8_t> d, size_t off) {
    return static_cast<int16_t>(rd_u16(d, off));
}

uint32_t rd_u32(std::span<const uint8_t> d, size_t off, uint32_t fallback = 0) {
    if (off + 4 > d.size()) return fallback;
    return (static_cast<uint32_t>(d[off]) << 24) | (static_cast<uint32_t>(d[off + 1]) << 16) |
           (static_cast<uint32_t>(d[off + 2]) << 8) | static_cast<uint32_t>(d[off + 3]);
}

struct RawPoint {
    double x = 0;
    double y = 0;
    bool on = true;
};

struct RawContours {
    std::vector<RawPoint> pts;
    std::vector<size_t> ends;  // exclusive end index of each contour
    bool ok = true;
};

struct TableReader {
    std::span<const uint8_t> data;
    uint32_t loca_off = 0;
    uint32_t glyf_off = 0;
    uint32_t glyf_len = 0;
    bool loca_long = false;
    uint16_t num_glyphs = 0;

    uint32_t glyph_span(uint16_t gid, uint32_t& len) const {
        if (gid >= num_glyphs) {
            len = 0;
            return 0;
        }
        uint32_t a = 0, b = 0;
        if (loca_long) {
            a = rd_u32(data, static_cast<size_t>(loca_off) + static_cast<size_t>(gid) * 4);
            b = rd_u32(data, static_cast<size_t>(loca_off) + (static_cast<size_t>(gid) + 1) * 4);
        } else {
            a = static_cast<uint32_t>(rd_u16(data, static_cast<size_t>(loca_off) + static_cast<size_t>(gid) * 2)) * 2u;
            b = static_cast<uint32_t>(rd_u16(data, static_cast<size_t>(loca_off) + (static_cast<size_t>(gid) + 1) * 2)) * 2u;
        }
        if (b <= a || b > glyf_len) {
            len = 0;
            return 0;
        }
        len = b - a;
        return glyf_off + a;
    }

    void read(uint16_t gid, int depth, RawContours& out) const {
        if (depth > 8 || out.pts.size() >= 65536) return;
        uint32_t len = 0;
        const uint32_t off = glyph_span(gid, len);
        if (len == 0) return;  // empty glyph (e.g. space)
        if (len < 10) {
            out.ok = false;
            return;
        }
        const int16_t ncont = rd_i16(data, off);
        size_t p = off + 10;
        const size_t limit = off + len;
        if (ncont >= 0) {
            const size_t nc = static_cast<size_t>(ncont);
            if (nc == 0) return;
            if (p + nc * 2 + 2 > limit) {
                out.ok = false;
                return;
            }
            std::vector<uint16_t> end_pts(nc);
            for (size_t i = 0; i < nc; ++i) {
                end_pts[i] = rd_u16(data, p);
                p += 2;
                if (i > 0 && end_pts[i] <= end_pts[i - 1]) {
                    out.ok = false;
                    return;
                }
            }
            const size_t npts = static_cast<size_t>(end_pts.back()) + 1;
            if (npts > 16384 || out.pts.size() + npts > 65536) {
                out.ok = false;
                return;
            }
            const uint16_t ins_len = rd_u16(data, p);
            p += 2;
            if (p + ins_len > limit) {
                out.ok = false;
                return;
            }
            p += ins_len;

            std::vector<uint8_t> flags(npts);
            for (size_t i = 0; i < npts;) {
                if (p >= limit) {
                    out.ok = false;
                    return;
                }
                const uint8_t f = data[p++];
                flags[i++] = f;
                if (f & 0x08u) {  // REPEAT_FLAG
                    if (p >= limit) {
                        out.ok = false;
                        return;
                    }
                    const uint8_t rep = data[p++];
                    if (i + rep > npts) {
                        out.ok = false;
                        return;
                    }
                    for (uint8_t r = 0; r < rep; ++r) flags[i++] = f;
                }
            }

            const size_t base = out.pts.size();
            out.pts.resize(base + npts);
            int32_t x = 0;
            for (size_t i = 0; i < npts; ++i) {
                const uint8_t f = flags[i];
                if (f & 0x02u) {  // X_SHORT_VECTOR
                    if (p >= limit) { out.ok = false; return; }
                    const uint8_t dx = data[p++];
                    x += (f & 0x10u) ? dx : -static_cast<int32_t>(dx);
                } else if (!(f & 0x10u)) {  // !SAME_OR_POSITIVE_X -> signed 16-bit delta
                    if (p + 2 > limit) { out.ok = false; return; }
                    x += rd_i16(data, p);
                    p += 2;
                }
                out.pts[base + i].x = static_cast<double>(x);
            }
            int32_t y = 0;
            for (size_t i = 0; i < npts; ++i) {
                const uint8_t f = flags[i];
                if (f & 0x04u) {  // Y_SHORT_VECTOR
                    if (p >= limit) { out.ok = false; return; }
                    const uint8_t dy = data[p++];
                    y += (f & 0x20u) ? dy : -static_cast<int32_t>(dy);
                } else if (!(f & 0x20u)) {
                    if (p + 2 > limit) { out.ok = false; return; }
                    y += rd_i16(data, p);
                    p += 2;
                }
                out.pts[base + i].y = static_cast<double>(y);
                out.pts[base + i].on = (f & 0x01u) != 0;
            }
            for (uint16_t ep : end_pts) out.ends.push_back(base + static_cast<size_t>(ep) + 1);
            return;
        }

        // Compound glyph (numberOfContours < 0).
        uint16_t flags = 0;
        bool more = true;
        int guard = 0;
        while (more && guard++ < 64) {
            if (p + 4 > limit) {
                out.ok = false;
                return;
            }
            flags = rd_u16(data, p);
            const uint16_t comp_gid = rd_u16(data, p + 2);
            p += 4;
            int32_t arg1 = 0, arg2 = 0;
            if (flags & 0x0001u) {  // ARG_1_AND_2_ARE_WORDS
                if (p + 4 > limit) { out.ok = false; return; }
                arg1 = rd_i16(data, p);
                arg2 = rd_i16(data, p + 2);
                p += 4;
            } else {
                if (p + 2 > limit) { out.ok = false; return; }
                arg1 = rd_i8(data, p);
                arg2 = rd_i8(data, p + 1);
                p += 2;
            }
            double a = 1.0, b = 0.0, c = 0.0, d = 1.0;
            auto f2dot14 = [&](size_t at) { return static_cast<double>(rd_i16(data, at)) / 16384.0; };
            if (flags & 0x0008u) {  // WE_HAVE_A_SCALE
                if (p + 2 > limit) { out.ok = false; return; }
                a = d = f2dot14(p);
                p += 2;
            } else if (flags & 0x0040u) {  // WE_HAVE_AN_X_AND_Y_SCALE
                if (p + 4 > limit) { out.ok = false; return; }
                a = f2dot14(p);
                d = f2dot14(p + 2);
                p += 4;
            } else if (flags & 0x0080u) {  // WE_HAVE_A_TWO_BY_TWO
                if (p + 8 > limit) { out.ok = false; return; }
                a = f2dot14(p);
                b = f2dot14(p + 2);
                c = f2dot14(p + 4);
                d = f2dot14(p + 6);
                p += 8;
            }
            RawContours child;
            read(comp_gid, depth + 1, child);
            if (!child.ok) {
                out.ok = false;
                return;
            }
            double dx = 0.0, dy = 0.0;
            if (flags & 0x0002u) {  // ARGS_ARE_XY_VALUES
                dx = static_cast<double>(arg1);
                dy = static_cast<double>(arg2);
                if (flags & 0x0800u) {  // SCALED_COMPONENT_OFFSET
                    const double tx = a * dx + b * dy;
                    const double ty = c * dx + d * dy;
                    dx = tx;
                    dy = ty;
                }
                if (flags & 0x0004u) {  // ROUND_XY_TO_GRID
                    dx = std::round(dx);
                    dy = std::round(dy);
                }
            } else {
                // Point matching: align child's point `arg2` with parent's point `arg1`.
                if (arg1 >= 0 && arg2 >= 0 && static_cast<size_t>(arg1) < out.pts.size() &&
                    static_cast<size_t>(arg2) < child.pts.size()) {
                    const auto& pp = out.pts[static_cast<size_t>(arg1)];
                    const auto& cp = child.pts[static_cast<size_t>(arg2)];
                    dx = pp.x - (a * cp.x + b * cp.y);
                    dy = pp.y - (c * cp.x + d * cp.y);
                }
            }
            const size_t base = out.pts.size();
            out.pts.reserve(base + child.pts.size());
            for (const auto& cp : child.pts) {
                out.pts.push_back({a * cp.x + b * cp.y + dx, c * cp.x + d * cp.y + dy, cp.on});
            }
            for (size_t e : child.ends) out.ends.push_back(base + e);
            more = (flags & 0x0020u) != 0;  // MORE_COMPONENTS
        }
        if (flags & 0x0100u) {  // WE_HAVE_INSTRUCTIONS
            if (p + 2 > limit) {
                out.ok = false;
                return;
            }
            const uint16_t ins = rd_u16(data, p);
            p += 2;
            if (p + ins > limit) out.ok = false;
        }
    }
};

void flatten_quad(Point p0, Point p1, Point p2, double tol, int depth, std::vector<Point>& edges) {
    // Distance of control point from chord midpoint.
    const Point mid{(p0.x + p2.x) * 0.5, (p0.y + p2.y) * 0.5};
    const double dx = p1.x - mid.x, dy = p1.y - mid.y;
    if (depth >= 10 || (dx * dx + dy * dy) <= tol * tol) {
        edges.push_back(p0);
        edges.push_back(p2);
        return;
    }
    const Point p01{(p0.x + p1.x) * 0.5, (p0.y + p1.y) * 0.5};
    const Point p12{(p1.x + p2.x) * 0.5, (p1.y + p2.y) * 0.5};
    const Point p012{(p01.x + p12.x) * 0.5, (p01.y + p12.y) * 0.5};
    flatten_quad(p0, p01, p012, tol, depth + 1, edges);
    flatten_quad(p012, p12, p2, tol, depth + 1, edges);
}

std::string family_from_name(std::string_view lower_name) {
    if (lower_name.find("mono") != std::string_view::npos) return "monospace";
    if (lower_name.find("serif") != std::string_view::npos) return "serif";
    return "sans-serif";
}

}  // namespace

std::vector<std::shared_ptr<TrueTypeFont>> TrueTypeFont::load_faces_from_file(
    const std::string& path) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return {};
    std::vector<uint8_t> bytes;
    std::array<uint8_t, 16384> buf{};
    size_t n = 0;
    while ((n = std::fread(buf.data(), 1, buf.size(), fp)) > 0) {
        if (bytes.size() + n > 96u * 1024u * 1024u) {  // Noto CJK TTCs are ~20-40 MB
            std::fclose(fp);
            return {};
        }
        bytes.insert(bytes.end(), buf.data(), buf.data() + n);
    }
    std::fclose(fp);
    const std::string fname = std::filesystem::path(path).filename().string();
    return load_faces_from_memory(std::move(bytes), fname);
}

std::shared_ptr<TrueTypeFont> TrueTypeFont::load_from_file(const std::string& path) {
    auto faces = load_faces_from_file(path);
    return faces.empty() ? nullptr : faces.front();
}

std::shared_ptr<TrueTypeFont> TrueTypeFont::load_from_memory(std::vector<uint8_t> bytes,
                                                             const std::string& debug_name) {
    auto faces = load_faces_from_memory(std::move(bytes), debug_name);
    return faces.empty() ? nullptr : faces.front();
}

std::vector<std::shared_ptr<TrueTypeFont>> TrueTypeFont::load_faces_from_memory(
    std::vector<uint8_t> bytes, const std::string& debug_name) {
    std::vector<std::shared_ptr<TrueTypeFont>> out;
    auto data = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
    if (data->size() < 12) return out;
    std::vector<size_t> dirs;
    if (rd_u32(*data, 0) == 0x74746366u) {  // 'ttcf' TrueType Collection
        if (data->size() < 16) return out;
        const uint32_t count = std::min<uint32_t>(rd_u32(*data, 8), 32);
        for (uint32_t i = 0; i < count; ++i) {
            const size_t rec = 12ULL + static_cast<size_t>(i) * 4ULL;
            if (rec + 4 > data->size()) break;
            // TTC table-record offsets are absolute from the start of the collection file.
            dirs.push_back(rd_u32(*data, rec));
        }
    } else {
        dirs.push_back(0);
    }
    for (size_t i = 0; i < dirs.size(); ++i) {
        auto font = std::make_shared<TrueTypeFont>();
        font->data_ = data;
        if (!font->parse(dirs[i])) continue;
        std::string suffix = debug_name;
        if (dirs.size() > 1) suffix += "#" + std::to_string(i);
        font->file_alias_ = suffix;
        if (font->name_.empty()) font->name_ = suffix;
        out.push_back(std::move(font));
    }
    return out;
}

bool TrueTypeFont::parse(size_t directory_offset) {
    if (!data_) return false;
    const std::span<const uint8_t> d(*data_);
    if (directory_offset > d.size() || d.size() - directory_offset < 12) return false;
    const uint32_t tag = rd_u32(d, directory_offset);
    if (tag != 0x00010000u && tag != 0x74727565u) return false;  // TTF outlines only ('OTTO' CFF unsupported)
    const uint16_t num_tables = rd_u16(d, directory_offset + 4);
    if (directory_offset + 12ULL + static_cast<uint64_t>(num_tables) * 16ULL > d.size()) return false;

    struct Tbl {
        uint32_t off = 0, len = 0;
        bool present = false;
    };
    Tbl head, hhea, maxp, hmtx, cmap, loca, glyf, os2, post, kern, name;
    auto find_table = [&](const char* key, Tbl& out) {
        const uint32_t want = (static_cast<uint32_t>(key[0]) << 24) |
                              (static_cast<uint32_t>(key[1]) << 16) |
                              (static_cast<uint32_t>(key[2]) << 8) | static_cast<uint32_t>(key[3]);
        for (uint16_t i = 0; i < num_tables; ++i) {
            const size_t rec = directory_offset + 12 + static_cast<size_t>(i) * 16;
            if (rd_u32(d, rec) == want) {
                const uint32_t off = rd_u32(d, rec + 8);
                const uint32_t len = rd_u32(d, rec + 12);
                if (static_cast<uint64_t>(off) + len > d.size()) return;
                out = {off, len, true};
                return;
            }
        }
    };
    find_table("head", head);
    find_table("hhea", hhea);
    find_table("maxp", maxp);
    find_table("hmtx", hmtx);
    find_table("cmap", cmap);
    find_table("loca", loca);
    find_table("glyf", glyf);
    find_table("OS/2", os2);
    find_table("post", post);
    find_table("kern", kern);
    find_table("name", name);

    if (!head.present || head.len < 54 || !hhea.present || hhea.len < 36 || !maxp.present ||
        maxp.len < 6 || !hmtx.present || !cmap.present || !loca.present || !glyf.present) {
        return false;
    }

    units_per_em_ = rd_u16(d, head.off + 18);
    if (units_per_em_ < 16 || units_per_em_ > 16384) return false;
    const int16_t loc_fmt = rd_i16(d, head.off + 50);
    if (loc_fmt != 0 && loc_fmt != 1) return false;
    loca_long_ = loc_fmt == 1;

    num_glyphs_ = rd_u16(d, maxp.off + 4);
    ascent_ = rd_i16(d, hhea.off + 4);
    descent_ = rd_i16(d, hhea.off + 6);
    line_gap_ = rd_i16(d, hhea.off + 8);
    num_hmetrics_ = rd_u16(d, hhea.off + 34);
    if (num_glyphs_ == 0 || num_hmetrics_ == 0 || num_hmetrics_ > num_glyphs_) return false;
    if (static_cast<uint64_t>(num_hmetrics_) * 4 > hmtx.len) return false;

    loca_off_ = loca.off;
    glyf_off_ = glyf.off;
    glyf_len_ = glyf.len;
    hmtx_off_ = hmtx.off;
    const uint64_t loca_need = (static_cast<uint64_t>(num_glyphs_) + 1) * (loca_long_ ? 4 : 2);
    if (loca_need > loca.len) return false;

    if (os2.present && os2.len >= 78) {
        const uint16_t weight = rd_u16(d, os2.off + 4);
        bold_ = weight >= 600;
        const uint16_t sel = rd_u16(d, os2.off + 62);
        italic_ = (sel & 0x01u) != 0;
        if (os2.len >= 90 && rd_u16(d, os2.off) >= 2) {
            const int16_t xh = rd_i16(d, os2.off + 86);
            if (xh > 0) x_height_ = xh;
        } else {
            x_height_ = static_cast<int16_t>(ascent_ / 2);
        }
    }
    if (post.present && post.len >= 12) {
        monospace_ = rd_u32(d, post.off + 12) != 0;
        underline_pos_ = rd_i16(d, post.off + 8);
        underline_thick_ = std::max<uint16_t>(1, rd_u16(d, post.off + 10));
    }

    // Pick the best Unicode cmap subtable: format 12 (3,10) > format 4 (3,1 / 0,3 / 0,4).
    const uint16_t nsub = rd_u16(d, cmap.off + 2);
    int best_score = -1;
    for (uint16_t i = 0; i < nsub; ++i) {
        const size_t rec = static_cast<size_t>(cmap.off) + 4 + static_cast<size_t>(i) * 8;
        if (rec + 8 > d.size()) break;
        const uint16_t plat = rd_u16(d, rec);
        const uint16_t enc = rd_u16(d, rec + 2);
        const uint32_t sub = rd_u32(d, rec + 4);
        if (sub + 4 > cmap.len) continue;
        const size_t abs_sub = static_cast<size_t>(cmap.off) + sub;
        const uint16_t fmt = rd_u16(d, abs_sub);
        int score = -1;
        if (fmt == 12 && (plat == 3 || plat == 0)) {
            if (sub + 16 > cmap.len) continue;
            const uint32_t length = rd_u32(d, abs_sub + 4);
            if (length < 16 || length > cmap.len - sub) continue;
            score = (plat == 3 && enc == 10) ? 5 : 4;
        } else if (fmt == 4 && (plat == 3 || plat == 0)) {
            const uint16_t length = rd_u16(d, abs_sub + 2);
            if (length < 16 || length > cmap.len - sub) continue;
            score = (plat == 3 && enc == 1) ? 3 : 2;
        }
        if (score > best_score) {
            best_score = score;
            cmap_sub_ = cmap.off + sub;
            cmap_format_ = fmt;
        }
    }
    if (best_score < 0) return false;

    // Microsoft 'kern' table, version 0, horizontal format 0 subtable only.
    if (kern.present && kern.len >= 4 && rd_u16(d, kern.off) == 0) {
        const uint16_t ntables = rd_u16(d, kern.off + 2);
        size_t kp = static_cast<size_t>(kern.off) + 4;
        for (uint16_t i = 0; i < ntables; ++i) {
            if (kp + 6 > d.size() || kp + 6 > static_cast<size_t>(kern.off) + kern.len) break;
            const uint16_t sub_len = rd_u16(d, kp + 2);
            const uint16_t cov = rd_u16(d, kp + 4);
            if (sub_len < 6 || kp + sub_len > static_cast<size_t>(kern.off) + kern.len) break;
            if ((cov & 0x01u) != 0 && (cov >> 8) == 0 && sub_len >= 14) {
                const uint16_t npairs = rd_u16(d, kp + 6);
                if (14ULL + static_cast<uint64_t>(npairs) * 6ULL <= sub_len) {
                    kern_pairs_off_ = static_cast<uint32_t>(kp + 14);
                    kern_npairs_ = npairs;
                    break;
                }
            }
            kp += sub_len;
        }
    }

    if (name.present && name.len >= 6 && name_.empty()) {
        const uint16_t count = rd_u16(d, name.off + 2);
        const uint16_t str_off = rd_u16(d, name.off + 4);
        // Prefer Typographic Family (ID 16) over legacy RIBBI Family (ID 1), Windows (platform 3,
        // UTF-16BE) over Macintosh (platform 1). Decode full UTF-16BE (including surrogate pairs)
        // so CJK / non-ASCII family names survive instead of being stripped to "".
        for (uint16_t want_id : {uint16_t{16}, uint16_t{1}}) {
            if (!name_.empty()) break;
            for (uint16_t want_plat : {uint16_t{3}, uint16_t{1}}) {
                if (!name_.empty()) break;
                for (uint16_t i = 0; i < count; ++i) {
                    const size_t rec = static_cast<size_t>(name.off) + 6 + static_cast<size_t>(i) * 12;
                    if (rec + 12 > d.size()) break;
                    if (rd_u16(d, rec + 6) == want_id && rd_u16(d, rec) == want_plat) {
                        const uint16_t slen = rd_u16(d, rec + 8);
                        const uint16_t soff = rd_u16(d, rec + 10);
                        const size_t s = static_cast<size_t>(name.off) + str_off + soff;
                        if (s <= d.size() && slen <= d.size() - s) {
                            std::string utf8;
                            if (want_plat == 3) {
                                for (uint16_t k = 0; k + 1 < slen; k += 2) {
                                    uint32_t cp = rd_u16(d, s + k);
                                    if (cp >= 0xD800 && cp <= 0xDBFF && k + 3 < slen) {
                                        const uint32_t lo = rd_u16(d, s + k + 2);
                                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                            cp = 0x10000u + ((cp - 0xD800u) << 10u) + (lo - 0xDC00u);
                                            k += 2;
                                        }
                                    }
                                    if (cp >= 0x20) util::append_utf8(utf8, cp);
                                }
                            } else {
                                for (uint16_t k = 0; k < slen; ++k) {
                                    if (d[s + k] >= 0x20) utf8.push_back(static_cast<char>(d[s + k]));
                                }
                            }
                            if (!utf8.empty()) name_ = utf8;
                            break;
                        }
                    }
                }
            }
        }
    }
    valid_ = true;

    // Phase 10.2: materialize hot-path lookup tables once per loaded face.
    advances_.assign(num_glyphs_, 0);
    if (num_hmetrics_ > 0) {
        for (uint32_t g = 0; g < num_glyphs_; ++g) {
            const uint32_t idx = std::min(g, static_cast<uint32_t>(num_hmetrics_ - 1));
            const size_t off = static_cast<size_t>(hmtx_off_) + static_cast<size_t>(idx) * 4;
            if (off + 2 <= d.size()) advances_[g] = rd_u16(d, off);
        }
    }
    if (kern_npairs_ > 0) {
        size_t cap = 16;
        while (cap < static_cast<size_t>(kern_npairs_) * 2) cap <<= 1;
        kern_slots_.assign(cap, KernSlot{});
        const size_t mask = cap - 1;
        for (uint32_t i = 0; i < kern_npairs_; ++i) {
            const size_t off = static_cast<size_t>(kern_pairs_off_) + static_cast<size_t>(i) * 6;
            if (off + 6 > d.size()) break;
            const uint32_t key = rd_u32(d, off);
            const int16_t val = rd_i16(d, off + 4);
            if (key == 0xFFFFFFFFu || val == 0) continue;
            const uint32_t kp1 = key + 1;
            size_t slot = (key * 2654435761u) & mask;
            while (kern_slots_[slot].key_plus1 != 0 && kern_slots_[slot].key_plus1 != kp1) {
                slot = (slot + 1) & mask;
            }
            if (kern_slots_[slot].key_plus1 == 0) kern_slots_[slot] = {kp1, val};
        }
    }
    for (uint32_t cp = 0; cp < 128; ++cp) {
        ascii_gid_[cp] = glyph_index(cp);
    }
    cache_ready_ = true;
    return true;
}

layout::FontMetrics TrueTypeFont::metrics_px(double font_size) const {
    const double scale = font_size / static_cast<double>(units_per_em_);
    layout::FontMetrics fm;
    fm.ascent = std::max(0.0, ascent_ * scale);
    fm.descent = std::max(0.0, -descent_ * scale);
    fm.line_gap = std::max(0.0, line_gap_ * scale);
    fm.x_height = std::max(0.0, x_height_ * scale);
    return fm;
}

double TrueTypeFont::underline_offset_px(double font_size) const {
    return -static_cast<double>(underline_pos_) * (font_size / units_per_em_);
}

double TrueTypeFont::underline_thickness_px(double font_size) const {
    return std::max(1.0, std::round(underline_thick_ * (font_size / units_per_em_)));
}

uint16_t TrueTypeFont::glyph_index(uint32_t cp) const {
    if (!valid_ || cp > 0x10FFFFu) return 0;
    if (cp < 128 && cache_ready_) return ascii_gid_[cp];
    const std::span<const uint8_t> d(*data_);
    if (cmap_format_ == 12) {
        const uint32_t ngroups = rd_u32(d, cmap_sub_ + 12);
        const size_t groups_off = static_cast<size_t>(cmap_sub_) + 16;
        if (groups_off + static_cast<uint64_t>(ngroups) * 12ULL > d.size()) return 0;
        size_t lo = 0, hi = ngroups;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            const size_t g = groups_off + mid * 12;
            const uint32_t start = rd_u32(d, g);
            const uint32_t end = rd_u32(d, g + 4);
            if (cp < start) hi = mid;
            else if (cp > end) lo = mid + 1;
            else {
                const uint64_t gid = static_cast<uint64_t>(rd_u32(d, g + 8)) + (cp - start);
                return gid < num_glyphs_ ? static_cast<uint16_t>(gid) : 0;
            }
        }
        return 0;
    }
    if (cmap_format_ == 4) {
        if (cp > 0xFFFFu) return 0;
        const uint16_t seg_x2 = rd_u16(d, cmap_sub_ + 6);
        if (seg_x2 == 0 || (seg_x2 & 1u) != 0) return 0;
        const size_t seg = seg_x2 / 2;
        const size_t end_off = static_cast<size_t>(cmap_sub_) + 14;
        const size_t start_off = end_off + seg_x2 + 2;
        const size_t delta_off = start_off + seg_x2;
        const size_t ro_off = delta_off + seg_x2;
        if (ro_off + seg_x2 > d.size()) return 0;
        size_t lo = 0, hi = seg;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (rd_u16(d, end_off + mid * 2) < cp) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= seg) return 0;
        const uint16_t start = rd_u16(d, start_off + lo * 2);
        if (cp < start) return 0;
        const uint16_t delta = rd_u16(d, delta_off + lo * 2);
        const uint16_t ro = rd_u16(d, ro_off + lo * 2);
        uint16_t gid = 0;
        if (ro == 0) {
            gid = static_cast<uint16_t>(cp + delta);
        } else {
            const size_t addr = ro_off + lo * 2 + ro + (cp - start) * 2ULL;
            if (addr + 2 > d.size()) return 0;
            gid = rd_u16(d, addr);
            if (gid != 0) gid = static_cast<uint16_t>(gid + delta);
        }
        return gid < num_glyphs_ ? gid : 0;
    }
    return 0;
}

int TrueTypeFont::advance_units(uint16_t gid) const noexcept {
    if (!valid_) return 0;
    if (cache_ready_) {
        return advances_[gid < num_glyphs_ ? gid : static_cast<uint16_t>(num_glyphs_ - 1)];
    }
    if (num_hmetrics_ == 0) return 0;
    const std::span<const uint8_t> d(*data_);
    const uint16_t idx = std::min<uint16_t>(gid, static_cast<uint16_t>(num_hmetrics_ - 1));
    return rd_u16(d, static_cast<size_t>(hmtx_off_) + static_cast<size_t>(idx) * 4);
}

double TrueTypeFont::advance_px(uint16_t gid, double font_size) const {
    return static_cast<double>(advance_units(gid)) * scale_for(font_size);
}

int TrueTypeFont::kerning_units(uint16_t left, uint16_t right) const noexcept {
    if (!valid_ || kern_npairs_ == 0) return 0;
    const uint32_t key = (static_cast<uint32_t>(left) << 16) | right;
    if (cache_ready_ && !kern_slots_.empty() && key != 0xFFFFFFFFu) {
        const size_t mask = kern_slots_.size() - 1;
        size_t slot = (key * 2654435761u) & mask;
        const uint32_t kp1 = key + 1;
        while (true) {
            const auto& s = kern_slots_[slot];
            if (s.key_plus1 == 0) return 0;
            if (s.key_plus1 == kp1) return s.value;
            slot = (slot + 1) & mask;
        }
    }
    const std::span<const uint8_t> d(*data_);
    size_t lo = 0, hi = kern_npairs_;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const size_t off = static_cast<size_t>(kern_pairs_off_) + mid * 6;
        const uint32_t k = rd_u32(d, off);
        if (k < key) lo = mid + 1;
        else hi = mid;
    }
    if (lo < kern_npairs_) {
        const size_t off = static_cast<size_t>(kern_pairs_off_) + lo * 6;
        if (off + 6 <= d.size() && rd_u32(d, off) == key) return rd_i16(d, off + 4);
    }
    return 0;
}

double TrueTypeFont::kerning_px(uint16_t left, uint16_t right, double font_size) const {
    return static_cast<double>(kerning_units(left, right)) * scale_for(font_size);
}

FontOutline TrueTypeFont::glyph_outline(uint16_t gid) const {
    FontOutline out;
    if (!valid_ || gid >= num_glyphs_) return out;
    TableReader tr{*data_, loca_off_, glyf_off_, glyf_len_, loca_long_, num_glyphs_};
    RawContours rc;
    tr.read(gid, 0, rc);
    if (!rc.ok || rc.pts.empty() || rc.ends.empty()) return out;

    const double tol = std::max(1.0, units_per_em_ / 256.0);
    size_t start = 0;
    auto emit_edge = [&](Point a, Point b) {
        out.edges.push_back(a);
        out.edges.push_back(b);
    };
    for (size_t end : rc.ends) {
        if (end <= start || end > rc.pts.size()) break;
        const size_t n = end - start;
        const RawPoint* pts = rc.pts.data() + start;
        auto pt = [&](size_t i) -> Point { return {pts[i % n].x, pts[i % n].y}; };
        auto on = [&](size_t i) -> bool { return pts[i % n].on; };

        Point origin{};
        size_t idx = 0;
        if (on(0)) {
            origin = pt(0);
            idx = 1;
        } else if (on(n - 1)) {
            origin = pt(n - 1);
            idx = 0;
        } else {
            origin = {(pt(n - 1).x + pt(0).x) * 0.5, (pt(n - 1).y + pt(0).y) * 0.5};
            idx = 0;
        }
        Point cur = origin;
        size_t consumed = 0;
        const size_t total = on(0) ? n - 1 : n;
        while (consumed < total) {
            const size_t i = idx + consumed;
            if (on(i)) {
                emit_edge(cur, pt(i));
                cur = pt(i);
                consumed += 1;
            } else {
                const Point ctrl = pt(i);
                if (consumed + 1 < total && on(i + 1)) {
                    flatten_quad(cur, ctrl, pt(i + 1), tol, 0, out.edges);
                    cur = pt(i + 1);
                    consumed += 2;
                } else {
                    const Point nxt = (consumed + 1 < total) ? pt(i + 1) : origin;
                    const Point implied = on(i + 1) ? nxt : Point{(ctrl.x + nxt.x) * 0.5, (ctrl.y + nxt.y) * 0.5};
                    flatten_quad(cur, ctrl, implied, tol, 0, out.edges);
                    cur = implied;
                    consumed += 1;
                }
            }
        }
        if (cur.x != origin.x || cur.y != origin.y) emit_edge(cur, origin);
        start = end;
    }
    if (!out.edges.empty()) {
        out.x_min = out.y_min = 1e30;
        out.x_max = out.y_max = -1e30;
        for (const auto& p : out.edges) {
            out.x_min = std::min(out.x_min, p.x);
            out.y_min = std::min(out.y_min, p.y);
            out.x_max = std::max(out.x_max, p.x);
            out.y_max = std::max(out.y_max, p.y);
        }
    }
    return out;
}

FontManager::FontManager()
    : FontManager({"/system/fonts", "/system/font", "/product/fonts", "/vendor/fonts",
                   "/usr/share/fonts/truetype/dejavu", "/usr/share/fonts/truetype/liberation",
                   "/usr/share/fonts/truetype/noto", "/usr/share/fonts/opentype/noto",
                   "/usr/share/fonts", "/System/Library/Fonts", "C:\\Windows\\Fonts"}) {}

FontManager::FontManager(std::vector<std::string> font_dirs) {
    for (auto& dir : font_dirs) load_directory(dir);
}

void FontManager::add_font_dir(std::string dir) { load_directory(dir); }

size_t FontManager::loaded_font_count() const { return faces_.size(); }

void FontManager::load_directory(const std::string& dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;
    std::vector<std::filesystem::path> paths;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        auto ext = util::to_ascii_lower(entry.path().extension().string());
        if (ext == ".ttf" || ext == ".ttc") paths.push_back(entry.path());
    }
    std::sort(paths.begin(), paths.end());
    for (const auto& p : paths) {
        for (auto& f : TrueTypeFont::load_faces_from_file(p.string())) {
            if (f) faces_.push_back(std::move(f));
        }
    }
}

void FontManager::ensure_meta() const {
    if (meta_.size() == faces_.size()) return;
    meta_.clear();
    meta_.reserve(faces_.size());
    for (const auto& f : faces_) {
        std::string lower = util::to_ascii_lower(f->name());
        std::string fam = family_from_name(lower);
        if (lower.find("sans") != std::string::npos || lower.find("arial") != std::string::npos ||
            lower.find("helvetica") != std::string::npos) {
            fam = "sans-serif";
        }
        const auto has_fallback_word = [](std::string_view s) {
            return s.find("cjk") != std::string_view::npos ||
                   s.find("fallback") != std::string_view::npos ||
                   s.find("emoji") != std::string_view::npos ||
                   s.find("symbols") != std::string_view::npos;
        };
        auto normalize = [](std::string_view s) {
            std::string norm;
            norm.reserve(s.size());
            for (unsigned char c : s) {
                if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
                if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80) {
                    norm.push_back(static_cast<char>(c));
                }
            }
            return norm;
        };
        std::string norm = normalize(lower);
        std::string alias = normalize(util::to_ascii_lower(f->file_alias()));
        const bool script_fb = has_fallback_word(lower) || has_fallback_word(alias);
        meta_.push_back({std::move(lower), std::move(fam), std::move(norm), std::move(alias),
                         script_fb});
    }
}

FontFace FontManager::select(const style::ComputedStyle& style) const {
    return select(style.font_families.get(), style.font_weight, style.font_style);
}

FontFace FontManager::select(const std::vector<std::string>& families, int font_weight,
                             style::FontStyle font_style) const {
    if (faces_.empty()) return {};
    const bool want_bold = font_weight >= 600;
    const bool want_italic = font_style != style::FontStyle::kNormal;

    uint64_t h = 14695981039346656037ULL ^ (want_bold ? 0x11ULL : 0x22ULL) ^
                 (want_italic ? 0x44ULL : 0x88ULL);
    for (const auto& raw : families) {
        for (unsigned char c : raw) { h ^= c; h *= 1099511628211ULL; }
        h ^= 0xFFu;
        h *= 1099511628211ULL;
    }
    if (h == 0) h = 1;
    auto& slot = select_cache_[h & (select_cache_.size() - 1)];
    if (slot.hash == h && slot.face_count == faces_.size()) return slot.face;

    ensure_meta();
    auto normalize_name = [](std::string_view v) {
        std::string n;
        n.reserve(v.size());
        for (unsigned char c : v) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80) {
                n.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
            }
        }
        return n;
    };
    std::vector<std::string> named;
    for (const auto& raw : families) {
        const std::string fam = util::to_ascii_lower(raw);
        if (fam != "serif" && fam != "sans-serif" && fam != "monospace" && fam != "system-ui" &&
            fam != "-apple-system" && fam != "cursive" && fam != "fantasy") {
            std::string n = normalize_name(raw);
            if (!n.empty()) named.push_back(std::move(n));
        }
    }
    std::string generic = "sans-serif";
    for (const auto& raw : families) {
        const std::string fam = util::to_ascii_lower(raw);
        if (fam == "serif" || fam == "sans-serif" || fam == "monospace") {
            generic = fam;
            break;
        }
        if (fam.find("mono") != std::string::npos || fam.find("courier") != std::string::npos ||
            fam.find("consolas") != std::string::npos) {
            generic = "monospace";
            break;
        }
        if (fam.find("serif") != std::string::npos && fam.find("sans") == std::string::npos) {
            generic = "serif";
            break;
        }
    }

    size_t best_idx = 0;
    int best_score = -100000;
    for (size_t i = 0; i < faces_.size(); ++i) {
        const auto& f = faces_[i];
        int score = 0;
        score += (meta_[i].family == generic) ? 100 : 0;
        for (size_t k = 0; k < named.size(); ++k) {
            if (meta_[i].norm_name.find(named[k]) != std::string::npos) {
                score += 80 - static_cast<int>(std::min<size_t>(k, 20));
                break;
            }
            if (!meta_[i].norm_alias.empty() &&
                meta_[i].norm_alias.find(named[k]) != std::string::npos) {
                score += 40 - static_cast<int>(std::min<size_t>(k, 20));
                break;
            }
        }
        if (meta_[i].script_fallback) score -= 40;  // keep Roboto/Noto Sans for Latin; CJK via fallback
        if (f->is_monospace() && generic == "monospace") score += 20;
        score += (f->is_bold() == want_bold) ? 30 : 0;
        score += (f->is_italic() == want_italic) ? 20 : 0;
        if (score > best_score) {
            best_score = score;
            best_idx = i;
        }
    }
    FontFace result{faces_[best_idx], want_italic && !faces_[best_idx]->is_italic(), false};
    slot = SelectSlot{h, faces_.size(), result};
    return result;
}

FontFace FontManager::select_for_codepoint(const FontFace& primary, uint32_t cp,
                                           uint16_t* out_gid) const {
    if (primary.font) {
        if (cp < 0x20) {
            if (out_gid) *out_gid = primary.font->glyph_index(cp);
            return primary;
        }
        const uint16_t gid = primary.font->glyph_index(cp);
        if (gid != 0) {
            if (out_gid) *out_gid = gid;
            return primary;
        }
    }
    for (const auto& f : faces_) {
        if (const uint16_t gid = f->glyph_index(cp); gid != 0) {
            if (out_gid) *out_gid = gid;
            return FontFace{f, primary.synthetic_italic, false};
        }
    }
    if (out_gid) *out_gid = primary.font ? primary.font->glyph_index(cp) : 0;
    return primary;
}

size_t GlyphKeyHash::operator()(const GlyphKey& k) const noexcept {
    size_t h = reinterpret_cast<uintptr_t>(k.font);
    h ^= static_cast<size_t>(k.gid) + 0x9E3779B9u + (h << 6) + (h >> 2);
    h ^= static_cast<size_t>(k.size_quarter_px) + 0x9E3779B9u + (h << 6) + (h >> 2);
    h ^= (static_cast<size_t>(k.italic) << 1) | static_cast<size_t>(k.bold);
    return h;
}

GlyphBitmap GlyphCache::rasterize(const FontFace& face, uint16_t gid, double font_size) const {
    GlyphBitmap gb;
    if (!face.font) return gb;
    FontOutline fo = face.font->glyph_outline(gid);
    if (fo.empty()) return gb;

    const double scale = font_size / face.font->units_per_em();
    const double shear = face.synthetic_italic ? 0.20 : 0.0;
    // Map font units (Y up) -> device pixels relative to baseline (Y down).
    // For italic shear around baseline: x' = x + shear * y_font; y_screen = -y_font.
    double xmin = 1e30, ymin = 1e30, xmax = -1e30, ymax = -1e30;
    std::vector<Point> dev;
    dev.reserve(fo.edges.size());
    for (const auto& p : fo.edges) {
        const double sx = (p.x + shear * p.y) * scale;
        const double sy = -p.y * scale;
        dev.push_back({sx, sy});
        xmin = std::min(xmin, sx);
        xmax = std::max(xmax, sx);
        ymin = std::min(ymin, sy);
        ymax = std::max(ymax, sy);
    }
    const int left = static_cast<int>(std::floor(xmin));
    const int top = static_cast<int>(std::floor(ymin));
    const int right = static_cast<int>(std::ceil(xmax));
    const int bottom = static_cast<int>(std::ceil(ymax));
    gb.left = left;
    gb.top = top;
    gb.width = std::max(0, right - left);
    gb.height = std::max(0, bottom - top);
    if (gb.width > 0 && gb.height > 0 && gb.width < 4096 && gb.height < 4096) {
        Canvas::rasterize_edges(dev, gb.width, gb.height, static_cast<double>(left),
                                static_cast<double>(top), gb.coverage, WindingRule::kNonZero);
    }
    return gb;
}

const GlyphBitmap& GlyphCache::get(const FontFace& face, uint16_t gid, double font_size) {
    const GlyphKey key{face.font.get(), gid,
                       static_cast<uint32_t>(std::clamp(std::lround(font_size * 4.0), 0L, 1L << 20)),
                       face.synthetic_italic, face.synthetic_bold};
    const size_t slot = ((static_cast<size_t>(gid) * 131u) ^
                         (static_cast<size_t>(key.size_quarter_px) * 17u) ^
                         (reinterpret_cast<uintptr_t>(key.font) >> 4)) &
                        (l1_.size() - 1);
    L1Entry& e = l1_[slot];
    if (e.bitmap && e.key == key) return *e.bitmap;
    auto it = cache_.find(key);
    if (it == cache_.end()) {
        auto [ins, ok] = cache_.emplace(key, rasterize(face, gid, font_size));
        (void)ok;
        it = ins;
    }
    e = L1Entry{key, &it->second};
    return it->second;
}

layout::FontMetrics TrueTypeTextMeasurer::metrics(const style::ComputedStyle& style) const {
    const FontFace face = fonts_->select(style);
    if (face.font) return face.font->metrics_px(style.font_size);
    return layout::BuiltinTextMeasurer{}.metrics(style);
}

double TrueTypeTextMeasurer::measure(std::string_view utf8, const style::ComputedStyle& style) const {
    const FontFace primary = fonts_->select(style);
    if (!primary.font) return layout::BuiltinTextMeasurer{}.measure(utf8, style);

    double width = 0.0;
    size_t pos = 0;
    uint16_t prev_gid = 0;
    const TrueTypeFont* prev_font = nullptr;
    const double primary_scale = primary.font->scale_for(style.font_size);
    while (pos < utf8.size()) {
        const uint32_t cp = layout::next_codepoint(utf8, pos);
        uint16_t gid = 0;
        if (cp < 0x80) {
            // Fast path: ASCII virtually always resolves on the primary face.
            gid = primary.font->glyph_index(cp);
            if (cp >= 0x20 && gid == 0) {
                const FontFace cur = fonts_->select_for_codepoint(primary, cp, &gid);
                if (!cur.font) break;
                if (prev_font == cur.font.get() && prev_gid != 0) {
                    width += static_cast<double>(cur.font->kerning_units(prev_gid, gid)) *
                             cur.font->scale_for(style.font_size);
                }
                width += static_cast<double>(cur.font->advance_units(gid)) *
                         cur.font->scale_for(style.font_size);
                prev_gid = gid;
                prev_font = cur.font.get();
                continue;
            }
            if (prev_font == primary.font.get() && prev_gid != 0) {
                width += static_cast<double>(primary.font->kerning_units(prev_gid, gid)) * primary_scale;
            }
            width += static_cast<double>(primary.font->advance_units(gid)) * primary_scale;
            prev_gid = gid;
            prev_font = primary.font.get();
            continue;
        }
        const FontFace cur = fonts_->select_for_codepoint(primary, cp, &gid);
        if (!cur.font) break;
        const double scale = cur.font->scale_for(style.font_size);
        if (prev_font == cur.font.get() && prev_gid != 0) {
            width += static_cast<double>(cur.font->kerning_units(prev_gid, gid)) * scale;
        }
        width += static_cast<double>(cur.font->advance_units(gid)) * scale;
        prev_gid = gid;
        prev_font = cur.font.get();
    }
    return std::max(0.0, width);
}

size_t TrueTypeTextMeasurer::fit_prefix(std::string_view utf8, double max_width,
                                        const style::ComputedStyle& style) const {
    if (utf8.empty()) return 0;
    const FontFace primary = fonts_->select(style);
    if (!primary.font) return layout::BuiltinTextMeasurer{}.fit_prefix(utf8, max_width, style);

    double width = 0.0;
    size_t pos = 0;
    size_t best = 0;
    uint16_t prev_gid = 0;
    const TrueTypeFont* prev_font = nullptr;
    while (pos < utf8.size()) {
        const size_t cp_start = pos;
        const uint32_t cp = layout::next_codepoint(utf8, pos);
        uint16_t gid = 0;
        const FontFace cur_face = fonts_->select_for_codepoint(primary, cp, &gid);
        if (!cur_face.font) break;
        const double scale = cur_face.font->scale_for(style.font_size);
        double next_w = width;
        if (prev_font == cur_face.font.get() && prev_gid != 0) {
            next_w += static_cast<double>(cur_face.font->kerning_units(prev_gid, gid)) * scale;
        }
        next_w += static_cast<double>(cur_face.font->advance_units(gid)) * scale;
        if (next_w > max_width && best > 0) break;
        width = next_w;
        best = pos;
        prev_gid = gid;
        prev_font = cur_face.font.get();
        if (best == cp_start) break;  // defensive: always advance >= 1 cp
    }
    return best == 0 ? [&] { size_t p = 0; layout::next_codepoint(utf8, p); return p; }() : best;
}

}  // namespace toy::paint

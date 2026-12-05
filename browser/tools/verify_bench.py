#!/usr/bin/env python3
"""Verifies pixel_crc32 & layout_hash of a toy-bench JSON against the pre-opt baseline.
Usage: python3 tools/verify_bench.py <bench.json>   (run from browser/)"""
import json, sys

REFERENCE = {
    "small": {
        "dom_nodes": 451,
        "css_rules": 68,
        "total_ms": 239.97,
        "style_ms": 2.992,
        "layout_ms": 0.998,
        "dl_ms": 0.146,
        "raster_ms": 13.865,
        "png_encode_ms": 215.581,
        "png_kib": 165.27,
        "pixel_crc32": "0x8033f29e",
        "layout_hash": "0xb3813fc8a5431a90"
    },
    "medium": {
        "dom_nodes": 4339,
        "css_rules": 518,
        "total_ms": 369.25,
        "style_ms": 81.09,
        "layout_ms": 11.61,
        "dl_ms": 1.53,
        "raster_ms": 32.16,
        "png_encode_ms": 232.73,
        "png_kib": 331.83,
        "pixel_crc32": "0xa00510af",
        "layout_hash": "0x300df05094d79f7c"
    },
    "large": {
        "dom_nodes": 43219,
        "css_rules": 2018,
        "total_ms": 3287.58,
        "style_ms": 2805.57,
        "layout_ms": 122.81,
        "dl_ms": 20.34,
        "raster_ms": 68.41,
        "png_encode_ms": 230.13,
        "png_kib": 331.82,
        "pixel_crc32": "0xaa77f257",
        "layout_hash": "0x9f96c850f5e42987"
    }
}

def main():
    cur = json.load(open(sys.argv[1]))
    ok = True
    for r in cur["results"]:
        o = REFERENCE[r["name"]]
        crc_ok = int(o["pixel_crc32"], 16) == r["pixel_crc32"]
        hash_ok = int(o["layout_hash"], 16) == r["layout_hash"]
        ok &= crc_ok and hash_ok
        print(f"{r['name']:6s} sum={r['total_ms']:7.2f}ms style={r['style_compute_ms']:7.2f} sel={r['selector_match_ms']:6.2f} "
              f"layout={r['layout_ms']:6.2f} dl={r['display_list_ms']:6.2f} raster={r['rasterize_ms']:6.2f} "
              f"png={r['png_unpremul_ms']+r['png_encode_ms']:6.2f} crc={'OK' if crc_ok else 'MISMATCH'} "
              f"hash={'OK' if hash_ok else 'MISMATCH'} ({hex(r['layout_hash'])})")
    print("ALL EXACT vs pre-optimization baseline:", ok)
    sys.exit(0 if ok else 1)

if __name__ == "__main__":
    main()

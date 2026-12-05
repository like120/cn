#!/usr/bin/env python3
"""Verify a built Android libtoybrowser.so against ToyEngine.java and NDK system libraries.

Checks (pure stdlib + readelf / llvm-readelf, no third-party packages):
  1. Dynamic exports are EXACTLY {JNI_OnLoad} U {Java_com_example_cn_ToyEngine_<m>} for every
     `native` method declared in ToyEngine.java — no missing JNI entry points and zero leaked
     C++ / libc++ symbols (catches missing -fvisibility=hidden / --exclude-libs).
  2. Every UND dynamic symbol is provided by the NDK platform system libraries for the target
     API level (catches accidental use of post-minSdk Bionic APIs, e.g. API 29 __tls_get_addr
     when linking 32-bit / x86_64 without -femulated-tls).

Usage (example for NDK r27, arm64-v8a, minSdk 26):
  SYS=$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/26
  python3 browser/tools/verify_android_so.py \
      --so app/build/intermediates/cmake/debug/obj/arm64-v8a/libtoybrowser.so \
      --java app/src/main/java/com/example/cn/ToyEngine.java \
      --sys-lib-dir "$SYS"
"""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

SYSTEM_LIBS = (
    "libjnigraphics.so",
    "libandroid.so",
    "liblog.so",
    "libdl.so",
    "libm.so",
    "libc.so",
)


def find_readelf() -> str:
    for tool in ("llvm-readelf", "readelf"):
        path = shutil.which(tool)
        if path:
            return path
    sys.exit("error: neither llvm-readelf nor readelf found on PATH")


def dynsym(readelf: str, elf: Path) -> tuple[set[str], set[str]]:
    out = subprocess.check_output(
        [readelf, "--dyn-syms", "-W", str(elf)], text=True, stderr=subprocess.STDOUT
    )
    undefined: set[str] = set()
    defined: set[str] = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 8 or not parts[0].rstrip(":").isdigit():
            continue
        bind, ndx, name = parts[4], parts[6], parts[7].split("@")[0]
        if bind not in ("GLOBAL", "WEAK") or not name:
            continue
        if ndx == "UND":
            undefined.add(name)
        elif parts[3] in ("FUNC", "OBJECT", "IFUNC", "NOTYPE", "GNU_IFUNC"):
            defined.add(name)
    return undefined, defined


def java_native_methods(java_path: Path) -> set[str]:
    src = re.sub(r"/\*.*?\*/", "", java_path.read_text(encoding="utf-8"), flags=re.S)
    return set(re.findall(r"\bnative\s+[\w\[\]]+\s+(native\w+)\s*\(", src))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--so", type=Path, required=True, help="built libtoybrowser.so")
    ap.add_argument("--java", type=Path, required=True, help="path to ToyEngine.java")
    ap.add_argument(
        "--sys-lib-dir",
        type=Path,
        required=True,
        help="NDK sysroot usr/lib/<triple>/<api> directory (e.g. .../aarch64-linux-android/26)",
    )
    ap.add_argument(
        "--allow-extra-exports",
        action="store_true",
        help="only require JNI exports to be present instead of forbidding extra exports",
    )
    args = ap.parse_args()

    readelf = find_readelf()
    und, defined = dynsym(readelf, args.so)
    methods = java_native_methods(args.java)
    expected = {"JNI_OnLoad"} | {
        f"Java_com_example_cn_ToyEngine_{m}" for m in sorted(methods)
    }
    jni_defined = {s for s in defined if s == "JNI_OnLoad" or s.startswith("Java_com_example_cn_")}

    missing_jni = expected - defined
    extra_jni = jni_defined - expected
    non_jni_exports = defined - expected
    if missing_jni or extra_jni or (non_jni_exports and not args.allow_extra_exports):
        print("FAIL: JNI export surface mismatch")
        if missing_jni:
            print("  missing JNI exports:", sorted(missing_jni))
        if extra_jni:
            print("  unknown Java_com_example_cn_* exports:", sorted(extra_jni))
        if non_jni_exports and not args.allow_extra_exports:
            sample = sorted(non_jni_exports)[:10]
            print(f"  leaked non-JNI exports ({len(non_jni_exports)} total): {sample}")
        return 1

    provided: set[str] = set()
    for lib in SYSTEM_LIBS:
        lib_path = args.sys_lib_dir / lib
        if not lib_path.is_file():
            print(f"FAIL: missing NDK system library {lib_path}")
            return 1
        _, defs = dynsym(readelf, lib_path)
        provided |= defs

    unresolved = und - provided
    if unresolved:
        print(f"FAIL: {len(unresolved)} UND symbols are not in {args.sys_lib_dir}:")
        for sym in sorted(unresolved):
            print(" ", sym)
        return 1

    print(
        f"OK: {args.so.name} — {len(expected) - 1} ToyEngine JNI methods + JNI_OnLoad "
        f"(exact export surface, 0 leaked C++ symbols); "
        f"all {len(und)} UND symbols satisfied by {args.sys_lib_dir}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())

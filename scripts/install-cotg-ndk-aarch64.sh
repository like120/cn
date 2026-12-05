#!/usr/bin/env bash
# Install a native ARM64 (Bionic) Android NDK r28c (28.2.13676358) for Code on the Go / AndroidIDE.
#
# Why: Code on the Go C-r-1102-1744 may ship/download the desktop x86_64 NDK under
#   ~/android-sdk/ndk/28.2.13676358
# which fails on ARM64 phones with:
#   /bin/sh: .../prebuilt/linux-x86_64/bin/clang++: not executable: 64-bit ELF file
#
# This script replaces ONLY that NDK directory with the Bionic-linked aarch64 build of the exact
# same NDK version (28.2.13676358 / r28c), leaving your existing CMake 3.22.1 untouched.
# Any existing x86_64 NDK is moved OUTSIDE ~/android-sdk/ndk so AGP does not see duplicate versions.
#
# Usage (inside Code on the Go's Terminal):
#   bash scripts/install-cotg-ndk-aarch64.sh

set -euo pipefail

NDK_VER="28.2.13676358"
SDK_ROOT="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/android-sdk}}"
NDK_PARENT="$SDK_ROOT/ndk"
NDK_DEST="$NDK_PARENT/$NDK_VER"
BACKUP_DEST="$HOME/ndk-${NDK_VER}-x86_64-backup"
ARCHIVE="$HOME/android-ndk-r28c-aarch64-linux-android.tar.xz"
URL="https://github.com/HomuHomu833/android-ndk-custom/releases/download/r28/android-ndk-r28c-aarch64-linux-android.tar.xz"
EXPECTED_SHA256="c540986ce9c4568c5cdc5adb04cbce7570f372f1f27314edd344e45e00f334f1"
EXTRACT_DIR="$HOME/.toy-ndk-r28c-extract"

echo "[1/5] Checking host architecture..."
ARCH="$(uname -m)"
case "$ARCH" in
    aarch64|arm64|armv8l) ;;
    *)
        echo "This script is for ARM64 Android devices (detected: $ARCH). Aborting."
        exit 1
        ;;
esac

if [ -x "$NDK_DEST/toolchains/llvm/prebuilt/linux-arm64/bin/clang++" ] || \
   [ -x "$NDK_DEST/toolchains/llvm/prebuilt/linux-aarch64/bin/clang++" ]; then
    if "$NDK_DEST"/toolchains/llvm/prebuilt/linux-*/bin/clang++ --version >/dev/null 2>&1; then
        echo "Native ARM64 NDK $NDK_VER is already installed and runnable at $NDK_DEST"
        exit 0
    fi
fi

echo "[2/5] Downloading Android NDK r28c (aarch64-linux-android, ~140 MiB)..."
if command -v curl >/dev/null 2>&1; then
    curl -fL --retry 3 -C - -o "$ARCHIVE" "$URL"
elif command -v wget >/dev/null 2>&1; then
    wget -c -O "$ARCHIVE" "$URL"
else
    echo "Neither curl nor wget found. Run: pkg install curl"
    exit 1
fi

echo "[3/5] Verifying SHA-256..."
if command -v sha256sum >/dev/null 2>&1; then
    ACTUAL_SHA256="$(sha256sum "$ARCHIVE" | awk '{print $1}')"
elif command -v shasum >/dev/null 2>&1; then
    ACTUAL_SHA256="$(shasum -a 256 "$ARCHIVE" | awk '{print $1}')"
else
    ACTUAL_SHA256="$(python3 -c 'import hashlib,sys;print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$ARCHIVE")"
fi
if [ "$ACTUAL_SHA256" != "$EXPECTED_SHA256" ]; then
    echo "SHA-256 mismatch! Expected $EXPECTED_SHA256, got $ACTUAL_SHA256"
    rm -f "$ARCHIVE"
    exit 1
fi
echo "SHA-256 OK: $ACTUAL_SHA256"

echo "[4/5] Extracting (this takes 1-3 minutes on a phone)..."
rm -rf "$EXTRACT_DIR"
mkdir -p "$EXTRACT_DIR"
tar --no-same-owner -xJf "$ARCHIVE" -C "$EXTRACT_DIR" 2>/dev/null || \
    tar --no-same-owner -xf "$ARCHIVE" -C "$EXTRACT_DIR"

EXTRACTED_NDK=""
for d in "$EXTRACT_DIR"/*; do
    if [ -f "$d/source.properties" ]; then
        EXTRACTED_NDK="$d"
        break
    fi
done
if [ -z "$EXTRACTED_NDK" ]; then
    echo "Could not find extracted NDK (missing source.properties) under $EXTRACT_DIR"
    exit 1
fi

echo "[5/5] Installing into $NDK_DEST..."
mkdir -p "$NDK_PARENT"
if [ -d "$NDK_DEST" ]; then
    rm -rf "$BACKUP_DEST"
    mv "$NDK_DEST" "$BACKUP_DEST"
    echo "Previous NDK moved to $BACKUP_DEST (outside ndk/ so AGP won't see duplicates)"
fi
mv "$EXTRACTED_NDK" "$NDK_DEST"
rm -rf "$EXTRACT_DIR" "$ARCHIVE"

# Convenience symlink for tools expecting linux-aarch64 (HomuHomu833 names it linux-arm64).
PREBUILT="$NDK_DEST/toolchains/llvm/prebuilt"
if [ -d "$PREBUILT/linux-arm64" ] && [ ! -e "$PREBUILT/linux-aarch64" ]; then
    ln -s linux-arm64 "$PREBUILT/linux-aarch64"
fi

echo ""
echo "Verifying clang++ runs on this device:"
"$PREBUILT"/linux-*/bin/clang++ --version | head -n 2
echo ""
echo "DONE! Native ARM64 NDK $NDK_VER installed at: $NDK_DEST"
echo "Now go back to Code on the Go and run :app:assembleDebug again."
echo "(If Gradle still caches the old failure, delete your project's app/.cxx folder first.)"

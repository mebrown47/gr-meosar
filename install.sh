#!/usr/bin/env bash
# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: MIT
# One-command user install for gr-meosar (no sudo required).
# Works with system GNU Radio 3.10+ (apt/dnf/pacman) and conda/radioconda environments.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/build"
NATIVE="${NATIVE:-ON}"
PYTHON="${PYTHON:-python3}"

fail() { echo "ERROR: $*" >&2; exit 1; }

echo "==> Checking prerequisites..."
command -v cmake >/dev/null 2>&1 || fail "cmake not found. On Debian/Ubuntu: sudo apt install build-essential cmake"
command -v "$PYTHON" >/dev/null 2>&1 || fail "$PYTHON not found."
"$PYTHON" -c "import numpy" >/dev/null 2>&1 || fail "numpy not found for $PYTHON."
"$PYTHON" -c "from gnuradio import gr; print('    GNU Radio', gr.version())" 2>/dev/null \
    || fail "GNU Radio Python bindings not found for $PYTHON. Install gnuradio (>= 3.10) or activate radioconda."

echo "==> Building libmeosar and dec406_hex (NATIVE=$NATIVE)..."
cmake -S "$SCRIPT_DIR" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DNATIVE="$NATIVE"
if command -v nproc >/dev/null 2>&1; then
    JOBS="$(nproc)"
else
    JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
fi
cmake --build "$BUILD_DIR" -j"$JOBS"

LIB_FILE=""
for cand in "$BUILD_DIR/libmeosar.so" "$BUILD_DIR/libmeosar.dylib"; do
    if [ -f "$cand" ]; then LIB_FILE="$cand"; break; fi
done
[ -n "$LIB_FILE" ] || fail "Built shared library not found in $BUILD_DIR"
[ -f "$BUILD_DIR/dec406_hex" ] || fail "dec406_hex not found in $BUILD_DIR"

# Pick target Python site-packages: active conda/venv if set, otherwise user site-packages.
if [ -n "${CONDA_PREFIX:-}" ] || [ -n "${VIRTUAL_ENV:-}" ]; then
    TARGET_SITE="$("$PYTHON" -c 'import sysconfig; print(sysconfig.get_path("purelib"))')"
else
    TARGET_SITE="$("$PYTHON" -c 'import site; print(site.getusersitepackages())')"
fi

PKG_DIR="$TARGET_SITE/gnuradio/meosar"
echo "==> Installing Python package into $PKG_DIR..."
mkdir -p "$TARGET_SITE/gnuradio"
rm -rf "$PKG_DIR"
cp -R "$SCRIPT_DIR/python/gnuradio/meosar" "$PKG_DIR"

# Bundle native library + dec406_hex directly inside the installed package (zero LD_LIBRARY_PATH needed).
cp -f "$LIB_FILE" "$PKG_DIR/"
cp -f "$BUILD_DIR/dec406_hex" "$PKG_DIR/dec406_hex"
chmod +x "$PKG_DIR/dec406_hex"

# Also copy into ~/.grc_gnuradio (and $CONDA_PREFIX GRC blocks dir if active).
mkdir -p "$HOME/.grc_gnuradio"
cp -f "$SCRIPT_DIR/grc/meosar_decoder.block.yml" "$HOME/.grc_gnuradio/meosar_decoder.block.yml"
if [ -n "${CONDA_PREFIX:-}" ] && [ -d "$CONDA_PREFIX/share/gnuradio/grc/blocks" ]; then
    cp -f "$SCRIPT_DIR/grc/meosar_decoder.block.yml" "$CONDA_PREFIX/share/gnuradio/grc/blocks/meosar_decoder.block.yml"
fi

# Clean up any legacy ~/.local/lib/libmeosar.so if present and update it to stay consistent.
if [ -f "$HOME/.local/lib/$(basename "$LIB_FILE")" ]; then
    cp -f "$LIB_FILE" "$HOME/.local/lib/$(basename "$LIB_FILE")"
fi
if [ -f "$HOME/.local/bin/dec406_hex" ]; then
    cp -f "$BUILD_DIR/dec406_hex" "$HOME/.local/bin/dec406_hex"
fi

echo "==> Running self-test..."
"$PYTHON" -m gnuradio.meosar.selftest

echo ""
echo "Installed gr-meosar successfully!"
echo "  Python package : $PKG_DIR"
echo "  GRC block YAML : $HOME/.grc_gnuradio/meosar_decoder.block.yml"
echo ""
echo "Next steps:"
echo "  1. Launch gnuradio-companion and find 'MEOSAR L-Band Decoder' under [MEOSAR]"
echo "  2. Or open an example flowgraph:"
echo "       gnuradio-companion $SCRIPT_DIR/examples/meosar_rtlsdr_soapy.grc"
echo "       gnuradio-companion $SCRIPT_DIR/examples/meosar_udp_soapy.grc"

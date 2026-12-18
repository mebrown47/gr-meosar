#!/usr/bin/env bash
# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: MIT
# Cleanly uninstalls gr-meosar from user site-packages / active environment and ~/.grc_gnuradio.
set -euo pipefail

PYTHON="${PYTHON:-python3}"

if [ -n "${CONDA_PREFIX:-}" ] || [ -n "${VIRTUAL_ENV:-}" ]; then
    TARGET_SITE="$("$PYTHON" -c 'import sysconfig; print(sysconfig.get_path("purelib"))')"
else
    TARGET_SITE="$("$PYTHON" -c 'import site; print(site.getusersitepackages())')"
fi

rm -rf "$TARGET_SITE/gnuradio/meosar"
rm -f "$HOME/.grc_gnuradio/meosar_decoder.block.yml"
rm -f "$HOME/.local/lib/libmeosar.so" "$HOME/.local/lib/libmeosar.dylib"
rm -f "$HOME/.local/bin/dec406_hex"

if [ -n "${CONDA_PREFIX:-}" ]; then
    rm -f "$CONDA_PREFIX/share/gnuradio/grc/blocks/meosar_decoder.block.yml"
fi

echo "Uninstalled gr-meosar."

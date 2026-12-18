# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: MIT
"""Quick installation self-test: python3 -m gnuradio.meosar.selftest"""

from __future__ import annotations

import sys

import numpy as np
import pmt
from gnuradio import blocks, gr
from gnuradio import meosar


def main() -> int:
    print("gr-meosar self-test")
    print(f"  GNU Radio : {gr.version()}")
    lib_path = meosar.find_meosar_library()
    print(f"  libmeosar : {lib_path}")

    dec406_path = meosar.find_dec406_binary()
    print(f"  dec406_hex: {dec406_path or 'NOT FOUND (406 field decoding disabled)'}")

    # 1. Verify dec406_hex field decode on a known orbitography frame
    if dec406_path:
        d = meosar.decode_406_hex("D0F186984D9C9207707DCF6B2FD27F", dec406_path)
        assert d is not None and d.get("country_code") == 271, f"unexpected dec406 result: {d}"
        print(f"  dec406 OK : Country {d['country_code']} ({d['country']}), ID {d.get('hex_id')}")

    # 2. Verify dynamic decimation for RTL-SDR (2.56 MS/s)
    eng = meosar.MeosarEngine(
        sample_rate=2.56e6,
        center_hz=1544.5e6,
        bands="galileo,glonass",
        enable_sgb=False,
        stats_s=0.0,
    )
    try:
        st = eng.stats()
        assert st.decimation == 20 and st.num_bands == 2
        print(f"  engine OK : 2.56 MS/s -> D1={st.decimation}, f1={st.band_rate_hz:.0f} Hz, {st.num_bands} bands")
    finally:
        eng.close()

    # 3. Verify GNU Radio flowgraph wiring (Vector Source -> meosar_decoder -> diag/out)
    tb = gr.top_block("meosar_selftest")
    zeros = np.zeros(25000, dtype=np.complex64)
    src = blocks.vector_source_c(zeros.tolist(), repeat=False)
    dec = meosar.meosar_decoder(
        samp_rate=2.5e6,
        center_freq=1544.5e6,
        bands="galileo,glonass",
        output_format="text",
        enable_sgb=False,
        live_mode=False,
        stats_interval_s=0.0,
    )
    dbg = blocks.message_debug(False, gr.log_levels.warn)
    tb.connect(src, dec)
    tb.msg_connect((dec, "out"), (dbg, "store"))
    tb.run()
    st2 = dec.get_stats()
    assert st2.samples_in == 25000, f"expected 25000 samples, got {st2.samples_in}"
    print(f"  GR block  : OK ({st2.samples_in} complex samples processed cleanly)")
    print("ALL CHECKS PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

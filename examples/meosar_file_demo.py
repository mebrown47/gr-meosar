#!/usr/bin/env python3
# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: MIT
"""Headless GNU Radio flowgraph demo: IQ file -> MEOSAR L-Band Decoder -> stdout / UDP."""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

# Allow running directly from the repo without installing first.
_REPO_PY = str(Path(__file__).resolve().parents[1] / "python")
if _REPO_PY not in sys.path:
    sys.path.insert(0, _REPO_PY)

import pmt
from gnuradio import blocks, gr, network
from gnuradio import meosar


class _PrintSink(gr.basic_block):
    """Simple message sink that prints decoded records to stdout."""

    def __init__(self, output_format: str) -> None:
        super().__init__(name="print_sink", in_sig=None, out_sig=None)
        self._fmt = output_format
        self.count = 0
        self.message_port_register_in(pmt.intern("in"))
        self.set_msg_handler(pmt.intern("in"), self._on_msg)

    def _on_msg(self, msg) -> None:
        self.count += 1
        if self._fmt == "json_pdu":
            vec = pmt.cdr(msg)
            data = bytes(pmt.u8vector_elements(vec)).decode("utf-8", errors="replace")
            print(data, flush=True)
        elif self._fmt == "text":
            print(pmt.symbol_to_string(msg), flush=True)
            print("-" * 60, flush=True)
        else:
            print(pmt.write_string(msg), flush=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="GNU Radio MEOSAR L-Band file decoder demo")
    ap.add_argument("iq_file", help="Path to raw cs16 or cf32 IQ recording")
    ap.add_argument("--format", choices=["cs16", "cf32"], default="cs16")
    ap.add_argument("--samp-rate", type=float, default=2.5e6)
    ap.add_argument("--center-freq", type=float, default=1544.5e6)
    ap.add_argument("--bands", default="galileo,glonass")
    ap.add_argument("--dur", type=float, default=0.0, help="Seconds to process (0 = full file)")
    ap.add_argument("--output-format", choices=["json_pdu", "pmt_dict", "text"], default="json_pdu")
    ap.add_argument("--no-dec406", action="store_true", help="Disable dec406_hex field decoding")
    ap.add_argument("--all-candidates", action="store_true", help="Emit unaccepted candidates too")
    ap.add_argument("--no-sgb", action="store_true")
    ap.add_argument("--udp", default="", help="Optional UDP destination HOST:PORT (json_pdu mode)")
    args = ap.parse_args()

    if not os.path.isfile(args.iq_file):
        print(f"File not found: {args.iq_file}", file=sys.stderr)
        return 1

    tb = gr.top_block("meosar_file_demo")

    if args.format == "cs16":
        src = blocks.file_source(gr.sizeof_short, args.iq_file, False, 0, 0)
        conv = blocks.interleaved_short_to_complex(False, False, 32768.0)
        tb.connect(src, conv)
        iq_out = conv
    else:
        src = blocks.file_source(gr.sizeof_gr_complex, args.iq_file, False, 0, 0)
        iq_out = src

    if args.dur > 0:
        head = blocks.head(gr.sizeof_gr_complex, int(args.dur * args.samp_rate))
        tb.connect(iq_out, head)
        iq_out = head

    dec = meosar.meosar_decoder(
        samp_rate=args.samp_rate,
        center_freq=args.center_freq,
        bands=args.bands,
        output_format=args.output_format,
        decode_406=not args.no_dec406,
        accepted_only=not args.all_candidates,
        enable_sgb=not args.no_sgb,
        live_mode=False,
        stats_interval_s=0.0,
    )
    sink = _PrintSink(args.output_format)

    tb.connect(iq_out, dec)
    tb.msg_connect((dec, "out"), (sink, "in"))

    if args.udp and args.output_format == "json_pdu":
        host, port = args.udp.rsplit(":", 1)
        udp = network.socket_pdu("UDP_CLIENT", host, port, 10000, False)
        tb.msg_connect((dec, "out"), (udp, "pdus"))

    tb.run()
    st = dec.get_stats()
    print(
        f"# done: {st.processed_s:.1f}s processed, "
        f"fgb_cand={st.fgb_candidates}, fgb_acc={st.fgb_accepted}, "
        f"sgb_acc={st.sgb_accepted}, emitted={sink.count}",
        file=sys.stderr,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

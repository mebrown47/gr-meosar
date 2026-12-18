#!/usr/bin/env python3
# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: MIT
"""Self-contained end-to-end test suite for standalone gr-meosar releases.

Synthesizes a valid Cospas-Sarsat 406 MHz FGB long-frame beacon burst inside the
Galileo MEOSAR L-band downlink (1544.095 MHz), streams it through GNU Radio's
meosar_decoder block, and verifies detection, demodulation, BCH decode, dec406
field parsing, PMT Dict / Pretty Text / JSON PDU modes, UDP Socket PDU delivery,
and GRC example compilation.
"""

from __future__ import annotations

import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from typing import List

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))

import numpy as np
import pmt
from gnuradio import blocks, gr, network
from gnuradio import meosar

# Known valid 1G long frame (bits 25..144 = 120 bits = 30 hex chars):
# Country 271 (Republic of Türkiye), Protocol 1 (User-Location), Orbitography "ESENB  "
TEST_HEX = "D0F186984D9C9207707DCF6B2FD27F"


def _synthesize_fgb_burst_iq(
    hex_payload: str = TEST_HEX,
    fs: float = 250e3,
    center_hz: float = 1544.1e6,
    burst_hz: float = 1544.095e6,
    burst_start_s: float = 2.0,
    total_s: float = 10.0,
    snr_db: float = -14.0,
    selftest_sync: bool = False,
) -> np.ndarray:
    """Synthesize a realistic C/S T.001 406 MHz FGB burst (160 ms CW + 144-bit Biphase-L at 400 bps).

    snr_db=-14 dB over 250 kHz corresponds to C/N0 ~ 40 dB-Hz (Eb/N0 ~ 13 dB),
    matching a strong real-world Galileo MEOSAR L-band downlink burst.
    """
    n_total = int(round(total_s * fs))
    rng = np.random.default_rng(12345)

    # Low-level complex AWGN background so detector noise median is well-defined.
    noise_sigma = 10.0 ** (-snr_db / 20.0) / np.sqrt(2.0)
    iq = (
        rng.standard_normal(n_total) + 1j * rng.standard_normal(n_total)
    ).astype(np.complex64) * np.float32(noise_sigma)

    # Build 144-bit frame: 15 ones bit-sync + 9-bit frame sync + 120-bit payload
    sync_bits = [0, 1, 1, 0, 1, 0, 0, 0, 0] if selftest_sync else [0, 0, 0, 1, 0, 1, 1, 1, 1]
    payload_val = int(hex_payload, 16)
    payload_bits = [(payload_val >> (119 - i)) & 1 for i in range(120)]
    bits = [1] * 15 + sync_bits + payload_bits
    assert len(bits) == 144

    # 160 ms unmodulated carrier + 360 ms Biphase-L (+/- 1.1 rad phase modulation at 400 bps)
    t_cw = 0.160
    t_data = len(bits) / 400.0
    n_burst = int(round((t_cw + t_data) * fs))
    t = np.arange(n_burst, dtype=np.float64) / fs

    phase = np.zeros(n_burst, dtype=np.float64)
    mod_idx = 1.1  # radians (C/S T.001 nominal)
    data_mask = t >= t_cw
    t_rel = t[data_mask] - t_cw
    bit_pos = t_rel * 400.0
    bit_idx = np.clip(bit_pos.astype(np.int64), 0, len(bits) - 1)
    half_idx = (bit_pos - bit_idx) >= 0.5
    bit_arr = np.array(bits, dtype=np.int8)[bit_idx]
    # Biphase-L: bit 1 -> +1 then -1; bit 0 -> -1 then +1
    sym = np.where(bit_arr == 1, np.where(half_idx, -1.0, 1.0), np.where(half_idx, 1.0, -1.0))
    phase[data_mask] = mod_idx * sym

    f_off = burst_hz - center_hz
    sig = np.exp(1j * (2.0 * np.pi * f_off * t + phase)).astype(np.complex64)

    i0 = int(round(burst_start_s * fs))
    iq[i0 : i0 + n_burst] += sig
    return iq


class _Collector(gr.basic_block):
    def __init__(self) -> None:
        super().__init__(name="collector", in_sig=None, out_sig=None)
        self.messages: List = []
        self._lock = threading.Lock()
        self.message_port_register_in(pmt.intern("in"))
        self.set_msg_handler(pmt.intern("in"), self._handle)

    def _handle(self, msg) -> None:
        with self._lock:
            self.messages.append(msg)


def _run_synth_flowgraph(iq: np.ndarray, output_format: str, udp_port: int = 0):
    tb = gr.top_block("test_standalone")
    src = blocks.vector_source_c(iq.tolist(), repeat=False)
    dec = meosar.meosar_decoder(
        samp_rate=250e3,
        center_freq=1544.1e6,
        bands="galileo",
        output_format=output_format,
        decode_406=True,
        accepted_only=True,
        enable_sgb=False,
        live_mode=False,
        stats_interval_s=0.0,
    )
    col = _Collector()
    tb.connect(src, dec)
    tb.msg_connect((dec, "out"), (col, "in"))

    if udp_port > 0:
        udp = network.socket_pdu("UDP_CLIENT", "127.0.0.1", str(udp_port), 10000, False)
        tb.msg_connect((dec, "out"), (udp, "pdus"))

    tb.run()
    time.sleep(0.1)
    return col.messages, dec.get_stats()


class TestStandaloneGrMeosar(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.iq = _synthesize_fgb_burst_iq()

    def test_synthetic_beacon_json_pdu_and_udp(self) -> None:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(("127.0.0.1", 0))
        sock.settimeout(0.2)
        port = sock.getsockname()[1]

        received: List[dict] = []
        stop = threading.Event()

        def _rx() -> None:
            while not stop.is_set():
                try:
                    data, _ = sock.recvfrom(65535)
                    received.append(json.loads(data.decode("utf-8")))
                except socket.timeout:
                    continue
                except OSError:
                    break

        t = threading.Thread(target=_rx, daemon=True)
        t.start()
        try:
            msgs, stats = _run_synth_flowgraph(self.iq, "json_pdu", udp_port=port)
            time.sleep(0.2)
        finally:
            stop.set()
            sock.close()
            t.join(timeout=1.0)

        self.assertGreaterEqual(len(msgs), 1, f"Expected decoded beacon, stats={stats}")
        self.assertEqual(len(received), len(msgs))
        rec = received[0]
        self.assertEqual(rec["hex"], TEST_HEX)
        self.assertEqual(rec["band"], "galileo")
        self.assertEqual(rec["accept"], "single")
        self.assertEqual(rec["decoded"]["country_code"], 271)
        self.assertIn("Türkiye", rec["decoded"]["country"])
        self.assertEqual(rec["decoded"]["hex_id"], "A1E30D309B39240")

    def test_synthetic_beacon_pmt_dict(self) -> None:
        msgs, _ = _run_synth_flowgraph(self.iq, "pmt_dict")
        self.assertGreaterEqual(len(msgs), 1)
        obj = pmt.to_python(msgs[0])
        self.assertEqual(obj["hex"], TEST_HEX)
        self.assertEqual(obj["decoded"]["country_code"], 271)

    def test_synthetic_beacon_pretty_text(self) -> None:
        msgs, _ = _run_synth_flowgraph(self.iq, "text")
        self.assertGreaterEqual(len(msgs), 1)
        txt = pmt.symbol_to_string(msgs[0])
        self.assertIn("GALILEO", txt)
        self.assertIn(TEST_HEX, txt)
        self.assertIn("Republic of Türkiye", txt)
        self.assertIn("Orbitography", txt)

    def test_grc_examples_compile(self) -> None:
        env = os.environ.copy()
        env["GRC_BLOCKS_PATH"] = str(ROOT / "grc")
        env["PYTHONPATH"] = str(ROOT / "python") + (
            ":" + env["PYTHONPATH"] if env.get("PYTHONPATH") else ""
        )
        with tempfile.TemporaryDirectory() as tmpdir:
            for name in ("meosar_rtlsdr_soapy.grc", "meosar_udp_soapy.grc"):
                res = subprocess.run(
                    ["grcc", "-o", tmpdir, str(ROOT / "examples" / name)],
                    env=env,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(res.returncode, 0, f"grcc failed for {name}:\n{res.stderr}")


if __name__ == "__main__":
    unittest.main(verbosity=2)

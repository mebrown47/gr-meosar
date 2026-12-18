# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: MIT
"""GNU Radio sync_block wrapping libmeosar's streaming L-band MEOSAR decoder."""

from __future__ import annotations

import json
import threading
from typing import Any, Dict, Optional

import numpy as np
import pmt
from gnuradio import gr

from ._dec406 import decode_406_hex, find_dec406_binary, format_pretty_record
from ._native import CHAN_DIAG, CHAN_OUT, MeosarEngine, MeosarStats, find_meosar_library

OUTPUT_JSON_PDU = "json_pdu"
OUTPUT_PMT_DICT = "pmt_dict"
OUTPUT_TEXT = "text"
_VALID_OUTPUT_FORMATS = (OUTPUT_JSON_PDU, OUTPUT_PMT_DICT, OUTPUT_TEXT)


def _py_to_pmt(val: Any) -> Any:
    """Recursively convert JSON-decoded Python values into GNU Radio PMT."""
    if val is None:
        return pmt.PMT_NIL
    # Check bool before int because bool subclasses int in Python.
    if isinstance(val, bool):
        return pmt.from_bool(val)
    if isinstance(val, int):
        return pmt.from_long(val)
    if isinstance(val, float):
        return pmt.from_double(val)
    if isinstance(val, str):
        return pmt.intern(val)
    if isinstance(val, list):
        vec = pmt.make_vector(len(val), pmt.PMT_NIL)
        for i, item in enumerate(val):
            pmt.vector_set(vec, i, _py_to_pmt(item))
        return vec
    if isinstance(val, dict):
        d = pmt.make_dict()
        for k, v in val.items():
            d = pmt.dict_add(d, pmt.intern(str(k)), _py_to_pmt(v))
        return d
    return pmt.intern(str(val))


def _obj_to_json_pdu(obj: Dict[str, Any], append_newline: bool) -> Any:
    """Convert a record dict into a GNU Radio PDU: cons(meta_dict, u8vector)."""
    meta = pmt.make_dict()
    for key in ("kind", "band", "accept", "hex", "f_hz", "t", "t_cw"):
        if key in obj:
            meta = pmt.dict_add(meta, pmt.intern(key), _py_to_pmt(obj[key]))

    dec = obj.get("decoded")
    if isinstance(dec, dict):
        for key in ("country", "protocol", "hex_id", "identification", "lat", "lon"):
            if key in dec:
                meta = pmt.dict_add(meta, pmt.intern(key), _py_to_pmt(dec[key]))

    json_str = json.dumps(obj, ensure_ascii=False)
    raw = (json_str + "\n" if append_newline else json_str).encode("utf-8")
    u8vec = pmt.to_pmt(np.frombuffer(raw, dtype=np.uint8).copy())
    return pmt.cons(meta, u8vec)


class meosar_decoder(gr.sync_block):
    """MEOSAR L-Band Beacon Decoder (Cospas-Sarsat 406 MHz FGB & SGB).

    Stream input:
      in0 (complex / fc32): Complex baseband IQ covering the selected SAR band(s),
                            typically centered at 1544.5 MHz at >= 2.0 MS/s for both
                            Galileo (1544.04-1544.16 MHz) and GLONASS-K (1544.84-1544.96 MHz),
                            or centered on a single band at >= 125 kS/s.

    Message outputs:
      out  : Decoded beacon records (FGB, relay-combined, fgb_match, fgb_repeat, sgb),
             optionally enriched with C/S T.001 / T.018 beacon fields via dec406_hex.
      diag : Periodic receiver stats and optional sub-threshold near-miss diagnostics.
    """

    def __init__(
        self,
        samp_rate: float = 2.5e6,
        center_freq: float = 1544.5e6,
        bands: str = "galileo,glonass",
        output_format: str = OUTPUT_JSON_PDU,
        decode_406: bool = True,
        accepted_only: bool = True,
        enable_sgb: bool = True,
        combine_relays: bool = True,
        repeat_combine: bool = True,
        fgb_thr_db: float = 13.0,
        chase_L: int = 10,
        with_llr: bool = False,
        live_mode: bool = True,
        append_newline: bool = False,
        diag_subthr: bool = False,
        stats_interval_s: float = 60.0,
        repeat_window_s: float = 1200.0,
        sgb_span_hz: float = 8000.0,
        sgb_thr: float = 20.0,
        sgb_prez: float = 7.0,
        fgb_threads: int = 0,
        sgb_threads: int = 4,
        start_ms: float = 0.0,
        block_s: float = 8.0,
        lib_path: str = "",
        dec406_path: str = "",
    ) -> None:
        if output_format not in _VALID_OUTPUT_FORMATS:
            raise ValueError(
                f"output_format must be one of {_VALID_OUTPUT_FORMATS}, got {output_format!r}"
            )
        if float(samp_rate) < 125e3:
            raise ValueError(f"samp_rate must be >= 125000 Hz, got {samp_rate}")

        # Verify library availability eagerly so GRC / script errors fail cleanly on init.
        self._resolved_lib_path = find_meosar_library(lib_path or None)
        self._decode_406 = bool(decode_406)
        self._dec406_bin = find_dec406_binary(dec406_path or None) if self._decode_406 else None

        super().__init__(
            name="meosar_decoder",
            in_sig=[np.complex64],
            out_sig=None,
        )

        self._out_port = pmt.intern("out")
        self._diag_port = pmt.intern("diag")
        self.message_port_register_out(self._out_port)
        self.message_port_register_out(self._diag_port)

        self._output_format = output_format
        self._append_newline = bool(append_newline)
        self._live = bool(live_mode)

        self._cfg = dict(
            sample_rate=float(samp_rate),
            center_hz=float(center_freq),
            bands=str(bands),
            fgb_thr_db=float(fgb_thr_db),
            chase_L=int(chase_L),
            combine_relays=bool(combine_relays),
            repeat_combine=bool(repeat_combine),
            repeat_window_s=float(repeat_window_s),
            with_llr=bool(with_llr),
            enable_sgb=bool(enable_sgb),
            sgb_span_hz=float(sgb_span_hz),
            sgb_thr=float(sgb_thr),
            sgb_prez=float(sgb_prez),
            fgb_threads=int(fgb_threads),
            sgb_threads=int(sgb_threads),
            diag_subthr=bool(diag_subthr),
            accepted_only=bool(accepted_only),
            live=bool(live_mode),
            start_ms=float(start_ms),
            block_s=float(block_s),
            stats_s=float(stats_interval_s),
            lib_path=self._resolved_lib_path,
        )

        self._engine: Optional[MeosarEngine] = None
        self._last_stats: Optional[MeosarStats] = None
        self._pub_stop = threading.Event()
        self._pub_thread: Optional[threading.Thread] = None
        self._drain_lock = threading.Lock()

    def set_output_format(self, output_format: str) -> None:
        if output_format not in _VALID_OUTPUT_FORMATS:
            raise ValueError(
                f"output_format must be one of {_VALID_OUTPUT_FORMATS}, got {output_format!r}"
            )
        self._output_format = output_format

    def set_decode_406(self, decode_406: bool) -> None:
        self._decode_406 = bool(decode_406)
        if self._decode_406 and not self._dec406_bin:
            self._dec406_bin = find_dec406_binary()

    def get_stats(self) -> MeosarStats:
        if self._engine is not None:
            return self._engine.stats()
        if self._last_stats is not None:
            return self._last_stats
        return MeosarStats(0, 0, 0, 0, 0, 0, 0, 0.0, 0.0, 0, 0)

    def _enrich_record(self, obj: Dict[str, Any]) -> Dict[str, Any]:
        if not self._decode_406 or not self._dec406_bin:
            return obj
        hexs = obj.get("hex")
        if hexs and (obj.get("ok") or obj.get("accept") or obj.get("kind") in ("fgb_match", "fgb_repeat")):
            decoded = decode_406_hex(str(hexs), self._dec406_bin)
            if decoded:
                obj["decoded"] = decoded
        return obj

    def _format_event(self, json_str: str) -> Any:
        obj = json.loads(json_str)
        if isinstance(obj, dict):
            obj = self._enrich_record(obj)
            if self._output_format == OUTPUT_TEXT:
                return pmt.intern(format_pretty_record(obj))
            if self._output_format == OUTPUT_PMT_DICT:
                return _py_to_pmt(obj)
            return _obj_to_json_pdu(obj, self._append_newline)
        return pmt.intern(json_str)

    def _drain_events(self) -> int:
        with self._drain_lock:
            if self._engine is None:
                return 0
            count = 0
            while True:
                ev = self._engine.poll()
                if ev is None:
                    break
                chan, json_str = ev
                msg = self._format_event(json_str)
                port = self._out_port if chan == CHAN_OUT else self._diag_port
                self.message_port_pub(port, msg)
                count += 1
            return count

    def _pub_loop(self) -> None:
        while not self._pub_stop.is_set():
            eng = self._engine
            if eng is None:
                break
            if eng.wait_event(100):
                self._drain_events()

    def start(self) -> bool:
        if self._engine is None:
            self._engine = MeosarEngine(**self._cfg)
        if self._live and (self._pub_thread is None or not self._pub_thread.is_alive()):
            self._pub_stop.clear()
            self._pub_thread = threading.Thread(
                target=self._pub_loop, name="meosar-pub", daemon=True
            )
            self._pub_thread.start()
        return True

    def work(self, input_items, output_items) -> int:
        in0 = input_items[0]
        if self._engine is not None and len(in0) > 0:
            self._engine.push_cf32(in0)
            if not self._live:
                self._drain_events()
        return len(in0)

    def stop(self) -> bool:
        self._pub_stop.set()
        if self._engine is not None:
            if not self._live:
                # Offline file playback: finish decoding the final block/tail before closing.
                self._engine.flush()
            else:
                self._engine.stop()
            if self._pub_thread is not None:
                self._pub_thread.join(timeout=1.0)
                self._pub_thread = None
            self._drain_events()
            self._last_stats = self._engine.stats()
            self._engine.close()
            self._engine = None
        return True

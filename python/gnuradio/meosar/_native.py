# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: MIT
"""ctypes bindings for libmeosar's streaming C engine API (src/engine.h)."""

from __future__ import annotations

import ctypes
import ctypes.util
import os
from dataclasses import dataclass
from pathlib import Path
from typing import List, Optional, Tuple

import numpy as np

CHAN_OUT = 0
CHAN_DIAG = 1


class _MeosarEngineCfg(ctypes.Structure):
    _fields_ = [
        ("sample_rate", ctypes.c_double),
        ("center_hz", ctypes.c_double),
        ("bands", ctypes.c_char_p),
        ("fgb_thr_db", ctypes.c_double),
        ("chase_L", ctypes.c_int),
        ("combine_relays", ctypes.c_int),
        ("repeat_combine", ctypes.c_int),
        ("repeat_window_s", ctypes.c_double),
        ("with_llr", ctypes.c_int),
        ("enable_sgb", ctypes.c_int),
        ("sgb_span_hz", ctypes.c_double),
        ("sgb_thr", ctypes.c_double),
        ("sgb_prez", ctypes.c_double),
        ("fgb_threads", ctypes.c_int),
        ("sgb_threads", ctypes.c_int),
        ("diag_subthr", ctypes.c_int),
        ("accepted_only", ctypes.c_int),
        ("live", ctypes.c_int),
        ("start_ms", ctypes.c_double),
        ("block_s", ctypes.c_double),
        ("stats_s", ctypes.c_double),
    ]


class _MeosarEngineStats(ctypes.Structure):
    _fields_ = [
        ("samples_in", ctypes.c_longlong),
        ("dropped_samples", ctypes.c_longlong),
        ("fgb_candidates", ctypes.c_longlong),
        ("fgb_accepted", ctypes.c_longlong),
        ("fgb_repeats", ctypes.c_longlong),
        ("sgb_accepted", ctypes.c_longlong),
        ("sgb_peaks", ctypes.c_longlong),
        ("processed_s", ctypes.c_double),
        ("band_rate_hz", ctypes.c_double),
        ("decimation", ctypes.c_int),
        ("num_bands", ctypes.c_int),
    ]


@dataclass(frozen=True)
class MeosarStats:
    samples_in: int
    dropped_samples: int
    fgb_candidates: int
    fgb_accepted: int
    fgb_repeats: int
    sgb_accepted: int
    sgb_peaks: int
    processed_s: float
    band_rate_hz: float
    decimation: int
    num_bands: int


def find_meosar_library(explicit_path: Optional[str] = None) -> str:
    """Locate libmeosar.so (or .dylib/.dll)."""
    candidates: List[Path] = []
    if explicit_path:
        candidates.append(Path(explicit_path).expanduser())
    env_path = os.environ.get("MEOSAR_LIB_PATH")
    if env_path:
        candidates.append(Path(env_path).expanduser())

    here = Path(__file__).resolve().parent
    lib_names = ("libmeosar.so", "libmeosar.dylib", "meosar.dll")

    # Bundled next to module or inside parent build/ directories (e.g. ~/meosar-rx/build/libmeosar.so)
    for base in (here, *here.parents[:6]):
        for name in lib_names:
            candidates.append(base / name)
            candidates.append(base / "build" / name)
            candidates.append(base / "lib" / name)

    # User-local install location
    local_lib = Path.home() / ".local" / "lib"
    for name in lib_names:
        candidates.append(local_lib / name)

    for cand in candidates:
        if cand.is_file():
            return str(cand)

    sys_lib = ctypes.util.find_library("meosar")
    if sys_lib:
        return sys_lib

    raise FileNotFoundError(
        "Could not locate libmeosar.so. Build meosar-rx (cmake --build build) "
        "or set MEOSAR_LIB_PATH=/path/to/libmeosar.so."
    )


def _load_lib(lib_path: Optional[str] = None) -> ctypes.CDLL:
    path = find_meosar_library(lib_path)
    lib = ctypes.CDLL(path)

    lib.meosar_engine_cfg_default.argtypes = [ctypes.POINTER(_MeosarEngineCfg)]
    lib.meosar_engine_cfg_default.restype = None

    lib.meosar_engine_new.argtypes = [
        ctypes.POINTER(_MeosarEngineCfg),
        ctypes.c_char_p,
        ctypes.c_size_t,
    ]
    lib.meosar_engine_new.restype = ctypes.c_void_p

    lib.meosar_engine_push_cf32.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_float),
        ctypes.c_size_t,
    ]
    lib.meosar_engine_push_cf32.restype = ctypes.c_int

    lib.meosar_engine_poll.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_int),
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_size_t),
    ]
    lib.meosar_engine_poll.restype = ctypes.c_int

    lib.meosar_engine_wait_event.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.meosar_engine_wait_event.restype = ctypes.c_int

    lib.meosar_engine_flush.argtypes = [ctypes.c_void_p]
    lib.meosar_engine_flush.restype = None

    lib.meosar_engine_stop.argtypes = [ctypes.c_void_p]
    lib.meosar_engine_stop.restype = None

    lib.meosar_engine_stats.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(_MeosarEngineStats),
    ]
    lib.meosar_engine_stats.restype = None

    lib.meosar_engine_free.argtypes = [ctypes.c_void_p]
    lib.meosar_engine_free.restype = None

    return lib


class MeosarEngine:
    """High-level Python wrapper over libmeosar's streaming C engine."""

    def __init__(
        self,
        sample_rate: float = 2.5e6,
        center_hz: float = 1544.5e6,
        bands: str = "galileo,glonass",
        fgb_thr_db: float = 13.0,
        chase_L: int = 10,
        combine_relays: bool = True,
        repeat_combine: bool = True,
        repeat_window_s: float = 1200.0,
        with_llr: bool = False,
        enable_sgb: bool = True,
        sgb_span_hz: float = 8000.0,
        sgb_thr: float = 20.0,
        sgb_prez: float = 7.0,
        fgb_threads: int = 0,
        sgb_threads: int = 4,
        diag_subthr: bool = False,
        accepted_only: bool = False,
        live: bool = True,
        start_ms: float = 0.0,
        block_s: float = 8.0,
        stats_s: float = 60.0,
        lib_path: Optional[str] = None,
    ) -> None:
        self._lib = _load_lib(lib_path)
        self._handle: Optional[int] = None
        self._poll_buf = ctypes.create_string_buffer(65536)

        cfg = _MeosarEngineCfg()
        self._lib.meosar_engine_cfg_default(ctypes.byref(cfg))

        self._bands_bytes = bands.encode("utf-8")
        cfg.sample_rate = float(sample_rate)
        cfg.center_hz = float(center_hz)
        cfg.bands = self._bands_bytes
        cfg.fgb_thr_db = float(fgb_thr_db)
        cfg.chase_L = int(chase_L)
        cfg.combine_relays = 1 if combine_relays else 0
        cfg.repeat_combine = 1 if repeat_combine else 0
        cfg.repeat_window_s = float(repeat_window_s)
        cfg.with_llr = 1 if with_llr else 0
        cfg.enable_sgb = 1 if enable_sgb else 0
        cfg.sgb_span_hz = float(sgb_span_hz)
        cfg.sgb_thr = float(sgb_thr)
        cfg.sgb_prez = float(sgb_prez)
        cfg.fgb_threads = int(fgb_threads)
        cfg.sgb_threads = int(sgb_threads)
        cfg.diag_subthr = 1 if diag_subthr else 0
        cfg.accepted_only = 1 if accepted_only else 0
        cfg.live = 1 if live else 0
        cfg.start_ms = float(start_ms)
        cfg.block_s = float(block_s)
        cfg.stats_s = float(stats_s)

        err = ctypes.create_string_buffer(512)
        handle = self._lib.meosar_engine_new(ctypes.byref(cfg), err, len(err))
        if not handle:
            msg = err.value.decode("utf-8", errors="replace") or "failed to initialize MEOSAR engine"
            raise ValueError(msg)
        self._handle = handle

    def push_cf32(self, samples: np.ndarray) -> int:
        """Push a 1D complex64 NumPy array (zero-copy when contiguous)."""
        if not self._handle:
            return -1
        arr = np.ascontiguousarray(samples, dtype=np.complex64)
        if arr.size == 0:
            return 0
        ptr = arr.ctypes.data_as(ctypes.POINTER(ctypes.c_float))
        return int(self._lib.meosar_engine_push_cf32(self._handle, ptr, arr.size))

    def poll(self) -> Optional[Tuple[int, str]]:
        """Pop one pending (channel, json_str) event, or None if queue is empty."""
        if not self._handle:
            return None
        chan = ctypes.c_int(0)
        length = ctypes.c_size_t(0)
        rc = self._lib.meosar_engine_poll(
            self._handle,
            ctypes.byref(chan),
            self._poll_buf,
            len(self._poll_buf),
            ctypes.byref(length),
        )
        if rc == 0:
            return None
        if rc < 0:
            # Buffer too small; resize and retry
            self._poll_buf = ctypes.create_string_buffer(max(int(length.value), len(self._poll_buf) * 2))
            rc = self._lib.meosar_engine_poll(
                self._handle,
                ctypes.byref(chan),
                self._poll_buf,
                len(self._poll_buf),
                ctypes.byref(length),
            )
            if rc <= 0:
                return None
        raw = self._poll_buf.raw[: int(length.value)]
        return int(chan.value), raw.decode("utf-8")

    def wait_event(self, timeout_ms: int = 100) -> bool:
        """Wait up to timeout_ms for a decoded event to arrive (releases GIL)."""
        if not self._handle:
            return False
        return bool(self._lib.meosar_engine_wait_event(self._handle, int(timeout_ms)))

    def drain(self) -> List[Tuple[int, str]]:
        """Pop all currently queued (channel, json_str) events."""
        out: List[Tuple[int, str]] = []
        while True:
            ev = self.poll()
            if ev is None:
                break
            out.append(ev)
        return out

    def flush(self) -> None:
        """Drain buffered IQ through the worker thread and wait until complete."""
        if self._handle:
            self._lib.meosar_engine_flush(self._handle)

    def stop(self) -> None:
        """Stop the worker thread promptly."""
        if self._handle:
            self._lib.meosar_engine_stop(self._handle)

    def stats(self) -> MeosarStats:
        """Return a snapshot of engine counters."""
        if not self._handle:
            return MeosarStats(0, 0, 0, 0, 0, 0, 0, 0.0, 0.0, 0, 0)
        st = _MeosarEngineStats()
        self._lib.meosar_engine_stats(self._handle, ctypes.byref(st))
        return MeosarStats(
            samples_in=int(st.samples_in),
            dropped_samples=int(st.dropped_samples),
            fgb_candidates=int(st.fgb_candidates),
            fgb_accepted=int(st.fgb_accepted),
            fgb_repeats=int(st.fgb_repeats),
            sgb_accepted=int(st.sgb_accepted),
            sgb_peaks=int(st.sgb_peaks),
            processed_s=float(st.processed_s),
            band_rate_hz=float(st.band_rate_hz),
            decimation=int(st.decimation),
            num_bands=int(st.num_bands),
        )

    def close(self) -> None:
        if self._handle:
            handle = self._handle
            self._handle = None
            self._lib.meosar_engine_free(handle)

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass

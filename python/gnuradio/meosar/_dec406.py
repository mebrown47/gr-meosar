# Copyright (c) 2026 Mike Brown
# SPDX-License-Identifier: MIT
"""Wrapper around third_party/dec406's MIT-licensed dec406_hex beacon field decoder."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from functools import lru_cache
from pathlib import Path
from typing import Any, Dict, List, Optional

_KEEP_PREFIXES = (
    "Protocol",
    "Country",
    "Hex ID",
    "23 Hex ID",
    "Identification",
    "Type",
    "TAC",
    "Serial",
    "MMSI",
    "Aircraft",
    "Vessel",
    "Radio call sign",
    "Position",
    "Orbitography ID",
    "UTC time",
    "Test Protocol",
    "Homing",
    "Frame Mode",
    "Battery",
    "GNSS Status",
    "Elapsed time",
    "Last position",
    "Altitude",
)

_POS_RE = re.compile(r"Position[^:]*:\s*([\d.]+)°?\s*([NS]),\s*([\d.]+)°?\s*([EW])")
_COUNTRY_RE = re.compile(r"^(\d+)\s*\((.+)\)$")


def find_dec406_binary(explicit_path: Optional[str] = None) -> Optional[str]:
    """Locate the dec406_hex executable (MIT-licensed Cospas-Sarsat 1G/2G field decoder)."""
    candidates: List[Path] = []
    if explicit_path:
        candidates.append(Path(explicit_path).expanduser())
    env_path = os.environ.get("MEOSAR_DEC406_PATH")
    if env_path:
        candidates.append(Path(env_path).expanduser())

    here = Path(__file__).resolve().parent
    for base in (here, *here.parents[:6]):
        candidates.append(base / "dec406_hex")
        candidates.append(base / "build" / "dec406_hex")
        candidates.append(base / "bin" / "dec406_hex")

    candidates.append(Path.home() / ".local" / "bin" / "dec406_hex")

    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)

    found = shutil.which("dec406_hex")
    return found


@lru_cache(maxsize=2048)
def _run_dec406_cached(tool: str, hex_upper: str) -> Optional[Dict[str, Any]]:
    try:
        res = subprocess.run(
            [tool, hex_upper],
            capture_output=True,
            text=True,
            timeout=5.0,
        )
    except (OSError, subprocess.SubprocessError):
        return None

    lines: List[str] = []
    country: Optional[str] = None
    country_code: Optional[int] = None
    protocol: Optional[str] = None
    hex_id: Optional[str] = None
    ident: Optional[str] = None
    lat: Optional[float] = None
    lon: Optional[float] = None

    for raw in res.stdout.splitlines():
        line = raw.strip()
        if not line.startswith(_KEEP_PREFIXES) or line in lines or line.startswith("Coordinates"):
            continue
        lines.append(line)
        k, _, v = line.partition(":")
        key = k.strip()
        val = v.strip()

        if key in ("Country", "Country Code"):
            m = _COUNTRY_RE.match(val)
            if m:
                country_code = int(m.group(1))
                country = m.group(2).strip()
            else:
                country = val
        elif key == "Protocol" and protocol is None:
            protocol = val
        elif key in ("Hex ID", "23 Hex ID") and hex_id is None:
            hex_id = val
        elif key in ("Identification", "Type") and ident is None:
            ident = val

        pm = _POS_RE.search(line)
        if pm and lat is None:
            la = float(pm.group(1)) * (1.0 if pm.group(2) == "N" else -1.0)
            lo = float(pm.group(3)) * (1.0 if pm.group(4) == "E" else -1.0)
            if (la, lo) != (0.0, 0.0) and abs(la) <= 90.0 and abs(lo) <= 180.0:
                lat, lon = la, lo

    if not lines:
        return None

    out: Dict[str, Any] = {"fields": lines[:16]}
    if country is not None:
        out["country"] = country
    if country_code is not None:
        out["country_code"] = country_code
    if protocol is not None:
        out["protocol"] = protocol
    if hex_id is not None:
        out["hex_id"] = hex_id
    if ident is not None:
        out["identification"] = ident
    if lat is not None and lon is not None:
        out["lat"] = lat
        out["lon"] = lon
    return out


def decode_406_hex(hex_str: str, tool_path: Optional[str] = None) -> Optional[Dict[str, Any]]:
    """Decode a 406 MHz FGB (22/30 hex chars) or SGB (63 hex chars) frame via dec406_hex."""
    if not hex_str:
        return None
    hex_clean = hex_str.strip().upper()
    if len(hex_clean) < 22:
        return None
    tool = tool_path or find_dec406_binary()
    if not tool:
        return None
    decoded = _run_dec406_cached(tool, hex_clean)
    if decoded is None:
        return None
    # Return a shallow copy so callers cannot mutate the LRU cache entry.
    copy = dict(decoded)
    copy["fields"] = list(decoded["fields"])
    return copy


def format_pretty_record(obj: Dict[str, Any]) -> str:
    """Format a decoded MEOSAR record dict into a compact, human-readable text block."""
    kind = obj.get("kind")
    if kind in ("start", "stat"):
        ts = obj.get("utc") or f"t={obj.get('t', 0.0):.1f}s"
        return (
            f"[{ts}] {kind.upper()} | cand={obj.get('cand', 0)} acc={obj.get('acc', 0)} "
            f"sgb={obj.get('sgb', 0)} dropped={obj.get('dropped_s', 0.0):.2f}s cpu={obj.get('cpu', 0.0):.2f}"
        )

    ts = obj.get("utc") or f"t={obj.get('t_cw', obj.get('t', 0.0)):.3f}s"
    band = str(obj.get("band", "?")).upper()
    f_mhz = float(obj.get("f_hz", 0.0)) / 1e6
    parts = [f"[{ts}] {band} {f_mhz:.4f} MHz"]

    if kind:
        parts.append(kind)
    if "ebn0" in obj:
        parts.append(f"Eb/N0 {float(obj['ebn0']):.2f} dB")
    if obj.get("accept"):
        parts.append(f"accept={obj['accept']}")
    if obj.get("combined"):
        parts.append(f"combined={obj['combined']}")
    if kind == "sgb" and obj.get("relays"):
        parts.append(f"relays={len(obj['relays'])}")

    lines = [" | ".join(parts)]

    hexs = obj.get("hex", "")
    dec = obj.get("decoded")
    if isinstance(dec, dict):
        id_part = f" (ID: {dec['hex_id']})" if dec.get("hex_id") else ""
        if hexs:
            lines.append(f"  Frame: {hexs}{id_part}")
        has_pos_field = any(fl.startswith("Position") for fl in dec.get("fields", []))
        if "lat" in dec and "lon" in dec and not has_pos_field:
            lines.append(f"  Position: {dec['lat']:.5f}, {dec['lon']:.5f}")
        for field_line in dec.get("fields", []):
            if field_line.startswith(("Hex ID:", "23 Hex ID:")):
                continue
            if field_line.startswith("Position") and "lat" in dec and "lon" in dec:
                lines.append(f"  {field_line} ({dec['lat']:.5f}, {dec['lon']:.5f})")
            else:
                lines.append(f"  {field_line}")
    elif hexs:
        lines.append(f"  Frame: {hexs}")

    return "\n".join(lines)

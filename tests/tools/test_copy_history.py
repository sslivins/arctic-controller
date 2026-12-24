"""tools/copy_history.py keeps the nine telemetry v3 values, and their nulls,
when it packs a source's samples for POST /api/test/seed-history (#429)."""

from __future__ import annotations

import importlib.util
import re
from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location("copy_history_tool", ROOT / "tools" / "copy_history.py")
ch = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ch)

# The firmware's flags3 bits, read from the header so the tool can't drift.
_HEADER = (ROOT / "main" / "history_storage.h").read_text()
_BITS = {name: int(bit) for name, bit in
         re.findall(r"HISTORY_TELEMETRY_(\w+)_VALID = 1 << (\d+)", _HEADER)}
FLAG3_OF = {
    "suc": "SUCTION", "dis": "DISCHARGE", "ipm": "IPM", "hz": "COMPRESSOR_HZ",
    "fan": "FAN", "eev": "EEV", "eev2": "EEV_AUX", "amps": "AC_CURRENT", "vdc": "DC_BUS",
}
VALUES = {"suc": -203, "dis": 512, "ipm": 401, "hz": 553, "fan": 640,
          "eev": 280, "eev2": 95, "amps": 87, "vdc": 3410}


def _sample(t: int, **v3) -> dict:
    s = {"t": t, "in": 300, "out": 350, "set": 450, "tank": 420, "mode": 1,
         "run": True, "conn": True, "p": 2100, "q": 6300, "cop": 3.0,
         "coil": -160, "air": -120}
    s.update(v3)
    return s


class FakeUnit:
    def __init__(self, samples: list[dict]):
        self.samples = samples

    def get(self, path: str, **params):
        assert path == "/api/heatpump/temperature-history"
        end = params["end"]
        # Like the firmware: a 4 h window ending at `end`.
        return {"start": end - 4 * 3600,
                "samples": [s for s in self.samples if end - 4 * 3600 < s["t"] <= end]}


def _unpack(body: bytes) -> list[tuple]:
    size = ch.TELEMETRY3.size
    assert len(body) % size == 0
    return [ch.TELEMETRY3.unpack_from(body, i) for i in range(0, len(body), size)]


def test_v3_keys_follow_the_firmware_flags3_bits():
    for bit, key in enumerate(ch.V3_KEYS):
        assert _BITS[FLAG3_OF[key]] == bit, key


def test_nine_values_and_each_null_survive_the_pack():
    latest = 1_000_000
    samples = [_sample(latest - 300, **VALUES)]
    for i, key in enumerate(ch.V3_KEYS):
        samples.append(_sample(latest - 270 + 30 * i, **{**VALUES, key: None}))
    body, fmt = ch.copy_telemetry(FakeUnit(samples), hours=1, shift=60, latest=latest)
    assert fmt == 3
    recs = _unpack(body)
    assert len(recs) == len(samples)
    for rec, src in zip(recs, samples):
        assert rec[0] == src["t"] + 60
        flags3, values = rec[14], rec[15:24]
        for bit, key in enumerate(ch.V3_KEYS):
            if src[key] is None:
                assert not flags3 & (1 << bit), key
                assert values[bit] == 0, key
            else:
                assert flags3 & (1 << bit), key
                assert values[bit] == src[key], key


def test_a_316_source_without_v3_fields_packs_format_2():
    latest = 1_000_000
    s = _sample(latest - 30)
    body, fmt = ch.copy_telemetry(FakeUnit([s]), hours=1, shift=0, latest=latest)
    assert fmt == 2
    assert len(body) == ch.TELEMETRY.size

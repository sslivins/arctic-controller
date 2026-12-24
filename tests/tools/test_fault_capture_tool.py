"""tools/fault_capture.py register CSV decoder (#429): register names come
from the arctic-macon catalog on the host, never from the firmware."""

from __future__ import annotations

import csv
import importlib.util
import io
import json
import subprocess
import sys
from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "fault_capture.py"
_spec = importlib.util.spec_from_file_location("fault_capture_tool", TOOL)
fc = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fc)


def _image(**at: int) -> list[int]:
    regs = [0] * 108
    for k, v in at.items():
        regs[int(k[1:])] = v
    return regs


# Suction -20 °C (236), discharge 50 °C, coil -17 °C (239), 60 Hz, EEV 15,
# DC bus 31 (x10 = 310 V), fan 70 (x10 = 700 RPM), power 25 (x100 = 2500 W).
FRAME = _image(r44=236, r45=50, r43=239, r48=60, r47=15, r51=31, r53=70, r21=25, r98=0)
CAPTURE = {
    "id": 7,
    "header": {"code": "P06", "complete": False},
    "frames": [
        {"t_ms": -1000, "unix": 1000, "mask": 3, "connected": True, "base": 0, "count": 108, "regs": FRAME},
        {"t_ms": 0, "marker": {"kind": "trigger", "code": "P06", "site": 11}},
        {"t_ms": 500, "gap_ms": 4000, "reason": "bus"},
        {"t_ms": 4500, "unix": 1005, "mask": 1, "connected": False, "base": 0, "count": 108,
         "regs": _image(r44=235)},
    ],
    "end": {"frames": 2, "truncated": True, "reason": "read_error"},
}


def _rows(text: str) -> list[dict]:
    return list(csv.DictReader(io.StringIO(text)))


def test_catalog_names_the_p06_registers():
    cat = fc.load_catalog()
    assert cat[44].name == "@44 A3 Suction temp"
    assert cat[45].name == "@45 A1 Discharge temp"
    assert cat[48].name == "@48 A14 Compressor frequency"
    assert cat[51].name == "@51 A7 DC bus voltage"
    assert cat[98].name.startswith("@98 o6 ")
    assert cat[44].signed and not cat[48].signed
    assert (cat[21].factor, cat[51].factor, cat[53].factor) == (100, 10, 10)


def test_capture_csv_values_gaps_and_markers():
    rows = _rows(fc.to_csv(CAPTURE))
    assert [r["kind"] for r in rows] == ["frame", "marker", "gap", "frame"]
    f = rows[0]
    assert f["@44 A3 Suction temp"] == "-20"
    assert f["@45 A1 Discharge temp"] == "50"
    assert f["@43 A2 Coil temp"] == "-17"
    assert f["@48 A14 Compressor frequency"] == "60"
    assert f["@51 A7 DC bus voltage"] == "310"
    assert f["@53 A10 DC (fan) motor speed"] == "700"
    assert f["@21 A9 Real-time power"] == "2500"
    assert f["@4"] == "0"                      # unnamed registers keep a raw column
    assert (f["t_ms"], f["unix"], f["mask"], f["connected"]) == ("-1000", "1000", "3", "1")
    assert rows[1]["detail"] == "trigger P06"
    assert rows[2]["detail"] == "bus 4000 ms"
    assert rows[2]["@44 A3 Suction temp"] == ""
    assert rows[3]["connected"] == "0" and rows[3]["@44 A3 Suction temp"] == "-21"


def test_saved_raw_decodes_as_one_frame():
    raw = {"now_ms": 123, "external_feed": False, "base": 0, "count": 108, "regs": FRAME}
    rows = _rows(fc.to_csv(raw))
    assert len(rows) == 1
    assert rows[0]["@44 A3 Suction temp"] == "-20"


def test_window_base_offsets_columns():
    doc = {"frames": [{"t_ms": 0, "unix": None, "mask": 1, "connected": True, "base": 44, "count": 2,
                       "regs": [236, 50]}]}
    rows = _rows(fc.to_csv(doc))
    assert rows[0]["@44 A3 Suction temp"] == "-20"
    assert rows[0]["@45 A1 Discharge temp"] == "50"
    assert rows[0]["unix"] == ""


def test_rejects_other_json():
    with pytest.raises(ValueError):
        fc.to_csv({"captures": []})


def test_decode_cli_offline(tmp_path):
    src = tmp_path / "cap.json"
    src.write_text(json.dumps(CAPTURE), encoding="utf-8")
    out = tmp_path / "cap.csv"
    r = subprocess.run([sys.executable, str(TOOL), "decode", str(src), "--csv", str(out)],
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    rows = _rows(out.read_text(encoding="utf-8"))
    assert rows[0]["@48 A14 Compressor frequency"] == "60"

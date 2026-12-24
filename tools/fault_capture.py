#!/usr/bin/env python3
"""List and download fault captures from an Arctic Controller (#429).

    python tools/fault_capture.py --url http://192.168.1.134 --key KEY list
    python tools/fault_capture.py --url ... --key KEY get ID [-o capture.json]
    python tools/fault_capture.py --url ... --key KEY get --all -o DIR
    python tools/fault_capture.py --url ... --key KEY get ID --csv capture.csv
    python tools/fault_capture.py decode capture.json [--csv out.csv]   # offline
    python tools/fault_capture.py decode raw.json                      # a saved /raw

`--csv` and `decode` turn a capture (or a saved GET /api/heatpump/raw) into a
CSV, one row per frame, one column per register named from the arctic-macon
register catalog (components/arctic-macon/docs/REGISTERS.md): "@44 A3 Suction
temp". Signed registers are sign-extended and documented x10/x100 scales are
applied; registers the catalog doesn't name keep their raw value. Gaps and
fault markers are rows of their own. The register map stays on the host: the
firmware only ever sends raw bytes (#121/#124).

A capture is every Macon register, one frame per image refresh, from 5 minutes
before a fault to 5 minutes after it. The download is JSON in the
/api/heatpump/raw shape, one entry per frame; `complete:false` means the
recording was cut short (power loss, flash error) and holds its verified
prefix only, and `end.truncated` says the
stream stopped early. Read-only: nothing on the device changes.
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import re
import sys
from pathlib import Path

BASE = "/api/heatpump/fault-captures"
REPO = Path(__file__).resolve().parent.parent
CATALOG = REPO / "components" / "arctic-macon" / "docs" / "REGISTERS.md"

# A row of the catalog's "offset | code | field | scale / notes" table.
_ROW = re.compile(r"^\|\s*@(\d+)\s*\|\s*([^|]*?)\s*\|\s*([^|]*?)\s*\|\s*([^|]*?)\s*\|\s*$")
_SCALE = re.compile(r"^[×x](\d+)\s*=")


class Register:
    def __init__(self, offset: int, code: str, field: str, scale: str):
        self.offset = offset
        self.code = "" if code in ("", "—", "-") else code
        self.field = re.sub(r"\s*\(`[^`]*`\)", "", field).strip()
        self.signed = "signed" in scale.lower() and "unsigned" not in scale.lower()
        m = _SCALE.match(scale.strip())
        self.factor = int(m.group(1)) if m else 1

    @property
    def name(self) -> str:
        return " ".join(x for x in (f"@{self.offset}", self.code, self.field) if x)

    def decode(self, raw: int):
        v = raw & 0xFF
        if self.signed and v > 127:
            v -= 256
        return v * self.factor


def load_catalog(path: Path = CATALOG) -> dict[int, Register]:
    """Named registers from the catalog's offset tables (first one wins)."""
    regs: dict[int, Register] = {}
    in_table = False
    for line in path.read_text(encoding="utf-8").splitlines():
        if re.match(r"^\|\s*offset\s*\|\s*code\s*\|\s*field\s*\|", line):
            in_table = True
            continue
        if not in_table:
            continue
        if not line.startswith("|"):
            in_table = False   # the catalog has one such table per window
            continue
        m = _ROW.match(line)
        if m and int(m.group(1)) not in regs:
            regs[int(m.group(1))] = Register(int(m.group(1)), m.group(2), m.group(3), m.group(4))
    if not regs:
        raise ValueError(f"{path}: no register table found")
    return regs


def _frames(doc: dict) -> list[dict]:
    """Capture frames, or a saved /raw as a single frame."""
    if "frames" in doc:
        return doc["frames"]
    if "regs" in doc:
        return [{"t_ms": 0, "unix": None, "mask": None, "connected": True,
                 "base": doc.get("base", 0), "count": doc.get("count", len(doc["regs"])),
                 "regs": doc["regs"], "now_ms": doc.get("now_ms")}]
    raise ValueError("not a capture download or a /raw response")


def to_csv(doc: dict, catalog: dict[int, Register] | None = None) -> str:
    """CSV text: t_ms, unix, kind, detail, mask, connected, then one column
    per register offset seen in any frame."""
    catalog = load_catalog() if catalog is None else catalog
    frames = _frames(doc)
    offsets: set[int] = set()
    for f in frames:
        if "regs" in f:
            base = int(f.get("base", 0))
            offsets.update(range(base, base + len(f["regs"])))
    cols = sorted(offsets)
    names = [catalog[o].name if o in catalog else f"@{o}" for o in cols]
    buf = io.StringIO()
    w = csv.writer(buf, lineterminator="\n")
    w.writerow(["t_ms", "unix", "kind", "detail", "mask", "connected", *names])
    for f in frames:
        if "regs" in f:
            base = int(f.get("base", 0))
            by_off = {base + i: v for i, v in enumerate(f["regs"])}
            vals = [(catalog[o].decode(by_off[o]) if o in catalog else by_off[o]) if o in by_off else ""
                    for o in cols]
            conn = f.get("connected")
            w.writerow([f.get("t_ms"), f.get("unix") if f.get("unix") is not None else "", "frame", "",
                        "" if f.get("mask") is None else f.get("mask"),
                        "" if conn is None else int(bool(conn)), *vals])
        elif "gap_ms" in f:
            w.writerow([f.get("t_ms"), "", "gap", f"{f.get('reason')} {f.get('gap_ms')} ms", "", "",
                        *([""] * len(cols))])
        elif "marker" in f:
            m = f["marker"]
            w.writerow([f.get("t_ms"), "", "marker", f"{m.get('kind')} {m.get('code')}", "", "",
                        *([""] * len(cols))])
    return buf.getvalue()


def session(key: str):
    import requests
    import urllib3

    urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)
    s = requests.Session()
    s.verify = False
    s.headers["X-API-Key"] = key
    return s


def get_json(s, url: str, timeout: float = 120):
    r = s.get(url, timeout=timeout)
    if r.status_code == 503:
        sys.exit(f"{url}: busy or unavailable (503): {r.text[:200]}")
    r.raise_for_status()
    return r.json()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--url")
    ap.add_argument("--key")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list")
    g = sub.add_parser("get")
    g.add_argument("id", nargs="?")
    g.add_argument("--all", action="store_true")
    g.add_argument("-o", "--out")
    g.add_argument("--csv", help="also write a register CSV (a directory with --all)")
    d = sub.add_parser("decode", help="saved capture or /raw JSON -> CSV (offline)")
    d.add_argument("file")
    d.add_argument("--csv", help="output path (default: stdout)")
    a = ap.parse_args()
    if a.cmd == "decode":
        text = to_csv(json.loads(Path(a.file).read_text(encoding="utf-8")))
        if a.csv:
            Path(a.csv).write_text(text, encoding="utf-8")
        else:
            sys.stdout.write(text)
        return 0
    if not a.url or not a.key:
        ap.error("--url and --key are required for list and get")
    base = a.url.rstrip("/")
    s = session(a.key)

    # The list is paged (newest last); merge every page.
    listing = get_json(s, f"{base}{BASE}?offset=0&limit=64")
    caps = list(listing.get("captures", []))
    while listing.get("captures") and len(caps) < listing.get("total", 0):
        page = get_json(s, f"{base}{BASE}?offset={len(caps)}&limit=64")
        if not page.get("captures"):
            break
        caps += page["captures"]
    listing["captures"] = caps
    if a.cmd == "list":
        caps = listing.get("captures", [])
        print(f"available={listing.get('available')} reason={listing.get('reason')} "
              f"gate={listing.get('gate')} region={listing.get('region')} captures={len(caps)}")
        for c in caps:
            print(f"  {c.get('id')}: {c.get('code')} at {c.get('trip_unix')} ({c.get('kind')}) "
                  f"frames={c.get('frames')} bytes={c.get('bytes')} complete={c.get('complete')} "
                  f"open={c.get('open')} close={c.get('close_reason')}")
        return 0

    ids = [c["id"] for c in listing.get("captures", [])] if a.all else [a.id]
    if not ids or ids == [None]:
        sys.exit("give a capture id or --all")
    out = Path(a.out) if a.out else None
    if a.all and out:
        out.mkdir(parents=True, exist_ok=True)
    csv_out = Path(a.csv) if getattr(a, "csv", None) else None
    if a.all and csv_out:
        csv_out.mkdir(parents=True, exist_ok=True)
    for cid in ids:
        data = get_json(s, f"{base}{BASE}/{cid}", timeout=300)
        text = json.dumps(data, indent=1)
        if csv_out is not None:
            cpath = csv_out / f"capture-{cid}.csv" if a.all else csv_out
            cpath.write_text(to_csv(data), encoding="utf-8")
        if out is None and csv_out is not None:
            continue
        if out is None:
            print(text)
            continue
        path = out / f"capture-{cid}.json" if a.all else out
        path.write_text(text)
        hdr = data.get("header", {})
        print(f"{cid}: {len(data.get('frames', []))} frames, complete={hdr.get('complete')}, "
              f"end={data.get('end')} -> {path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""List and download fault captures from an Arctic Controller (#429).

    python tools/fault_capture.py --url http://192.168.1.134 --key KEY list
    python tools/fault_capture.py --url ... --key KEY get ID [-o capture.json]
    python tools/fault_capture.py --url ... --key KEY get --all -o DIR

A capture is every Macon register, one frame per image refresh, from 5 minutes
before a fault to 5 minutes after it. The download is JSON in the
/api/heatpump/raw shape, one entry per frame; `complete:false` means the
recording was cut short (power loss, flash error) and holds its verified
prefix only, and `end.truncated` says the
stream stopped early. Read-only: nothing on the device changes.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import requests
import urllib3

urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)
BASE = "/api/heatpump/fault-captures"


def session(key: str) -> requests.Session:
    s = requests.Session()
    s.verify = False
    s.headers["X-API-Key"] = key
    return s


def get_json(s: requests.Session, url: str, timeout: float = 120):
    r = s.get(url, timeout=timeout)
    if r.status_code == 503:
        sys.exit(f"{url}: busy or unavailable (503): {r.text[:200]}")
    r.raise_for_status()
    return r.json()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--url", required=True)
    ap.add_argument("--key", required=True)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list")
    g = sub.add_parser("get")
    g.add_argument("id", nargs="?")
    g.add_argument("--all", action="store_true")
    g.add_argument("-o", "--out")
    a = ap.parse_args()
    base = a.url.rstrip("/")
    s = session(a.key)

    listing = get_json(s, base + BASE)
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
    for cid in ids:
        data = get_json(s, f"{base}{BASE}/{cid}", timeout=300)
        text = json.dumps(data, indent=1)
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

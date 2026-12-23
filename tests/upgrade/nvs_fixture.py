#!/usr/bin/env python3
"""NVS continuity fixtures for the USB partition-table migration (#429).

The migration keeps NVS and erases the history partition. This proves both
through the API, before and after the USB step:

    issue    (test firmware) pair a fixture Home Assistant client; its token
             goes to --secret-file (mode 0600), never to stdout
    capture  record the HA clients, the client token working, the 8443
             identity certificate fingerprint, TLS status, settings, events
             and the newest telemetry sample
    cleanup  revoke the fixture client and delete the token file
    check    --expect migrated: same clients, token, certificate, settings and
             API key (NVS); every pre-USB event gone (history erased); a
             telemetry sample newer than the migration arrives (bounded wait)
             --expect restored: all of that, and the pre-USB events are back

Env: ARCTIC_URL, ARCTIC_API_KEY (and ARCTIC_HA_URL, default https://host:8443).
Prints only names, ids, counts and hashes.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import socket
import ssl
import sys
import time
from pathlib import Path
from urllib.parse import urlsplit

import requests
import urllib3

urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)
sys.path.insert(0, str(Path(__file__).resolve().parent))
import upgrade_check  # noqa: E402

BASE = os.environ.get("ARCTIC_URL", "http://arctic.local").rstrip("/")
KEY = os.environ.get("ARCTIC_API_KEY", "")
HOST = urlsplit(BASE).hostname
HA = os.environ.get("ARCTIC_HA_URL", f"https://{HOST}:8443").rstrip("/")
FIXTURE_NAME = "usb-migration-fixture"


def _s() -> requests.Session:
    s = requests.Session()
    s.verify = False
    s.headers["Connection"] = "close"
    return s


def _get(path: str, **kw):
    r = _s().get(BASE + path, headers={"X-API-Key": KEY}, timeout=15, **kw)
    r.raise_for_status()
    return r.json()


def cert_sha256(port: int = 8443) -> str:
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    with socket.create_connection((HOST, port), timeout=10) as raw:
        with ctx.wrap_socket(raw, server_hostname=HOST) as tls:
            return hashlib.sha256(tls.getpeercert(binary_form=True)).hexdigest()


def token_works(token: str) -> bool:
    r = _s().get(f"{HA}/api/v1/state", headers={"Authorization": f"Bearer {token}"}, timeout=15)
    return r.status_code == 200


def _event_key(e: dict) -> tuple:
    return (e.get("type"), e.get("timestamp"), e.get("boot_id"), e.get("uptime_ms"), e.get("payload"))


def events() -> list[tuple]:
    out, offset = [], 0
    while True:
        d = _get(f"/api/events?limit=100&offset={offset}")
        page = d.get("events", [])
        out += [_event_key(e) for e in page]
        offset += len(page)
        if not page or offset >= d.get("total", 0):
            return out


def newest_sample() -> int:
    d = _get("/api/heatpump/temperature-history")
    samples = d.get("samples") or []
    return max((s["t"] for s in samples), default=0)


def capture(secret: Path | None) -> dict:
    ha = _get("/api/ha/status")
    snap = {
        "ha_paired": ha.get("paired"),
        "ha_clients": sorted([c["id"], c["name"], c["scope"], c["created_at"]] for c in ha.get("clients", [])),
        "cert_sha256": cert_sha256(),
        "tls": {k: v for k, v in _get("/api/tls/status").items() if k != "https_active"},
        "settings": upgrade_check.read_settings(upgrade_check.Device(BASE, KEY)),
        "events": events(),
        "newest_sample": newest_sample(),
        "taken_unix": int(time.time()),
    }
    if secret is not None:
        snap["fixture_token_ok"] = token_works(secret.read_text().strip())
    return snap


def cmd_issue(a) -> int:
    r = _s().post(f"{BASE}/api/test/ha-token", params={"name": FIXTURE_NAME, "scope": "read"}, timeout=15)
    r.raise_for_status()
    tok = r.json()["token"]
    fd = os.open(a.secret_file, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as fh:
        fh.write(tok)
    if not token_works(tok):
        sys.exit("the fixture token does not authenticate")
    print(f"fixture HA client '{FIXTURE_NAME}' paired; token in {a.secret_file}")
    return 0


def cmd_capture(a) -> int:
    snap = capture(Path(a.secret_file) if a.secret_file else None)
    if a.secret_file and not snap.get("fixture_token_ok"):
        sys.exit("the fixture token does not authenticate before the USB step")
    if not any(c[1] == FIXTURE_NAME for c in snap["ha_clients"]) and a.secret_file:
        sys.exit("the fixture client is not listed")
    if not snap["events"]:
        sys.exit("no events before the USB step: nothing to prove erasure with")
    Path(a.out).write_text(json.dumps(snap, indent=1, sort_keys=True))
    print(f"captured: {len(snap['ha_clients'])} HA client(s), cert {snap['cert_sha256'][:16]}, "
          f"{len(snap['events'])} events, newest sample {snap['newest_sample']}")
    return 0


def check(before: dict, after: dict, expect: str) -> list[str]:
    bad = []
    # "before" was read back from JSON and "after" is fresh: compare both in
    # their JSON form (tuples and lists would never compare equal).
    def norm(v):
        return json.loads(json.dumps(v, sort_keys=True))
    for k in ("ha_paired", "ha_clients", "cert_sha256", "tls", "settings"):
        if norm(before[k]) != norm(after[k]):
            bad.append(f"{k} changed across the USB step")
    if "fixture_token_ok" in before and after.get("fixture_token_ok") is not True:
        bad.append("the fixture HA token no longer authenticates")
    old = set(map(tuple, before["events"]))
    now = set(map(tuple, after["events"]))
    if expect == "migrated":
        kept = old & now
        if kept:
            bad.append(f"{len(kept)} pre-USB event(s) survived: history was not erased")
    else:
        lost = old - now
        if lost:
            bad.append(f"{len(lost)} pre-USB event(s) missing after the restore")
    return bad


def cmd_check(a) -> int:
    before = json.loads(Path(a.before).read_text())
    secret = Path(a.secret_file) if a.secret_file else None
    after = capture(secret)
    bad = check(before, after, a.expect)
    # Telemetry recovers: a sample newer than the USB step (the 30 s cut,
    # plus boot) within a bounded wait.
    since = before["taken_unix"]
    newest = after["newest_sample"]
    if newest <= since:
        try:
            newest = upgrade_check.wait_until(
                lambda: (lambda t: t if t > since else 0)(newest_sample()),
                a.telemetry_timeout, "a telemetry sample after the USB step", poll=5.0)
        except upgrade_check.CheckError:
            bad.append(f"no telemetry sample after {since} within {a.telemetry_timeout:.0f} s")
    if a.out:
        Path(a.out).write_text(json.dumps({"expect": a.expect, "problems": bad, "newest_sample": newest,
                                           "events_before": len(before["events"]),
                                           "events_after": len(after["events"]),
                                           "ha_clients": len(after["ha_clients"]),
                                           "cert_sha256": after["cert_sha256"]}, indent=1))
    for b in bad:
        print(f"::error::{b}")
    if bad:
        return 1
    print(f"OK ({a.expect}): HA clients, token, certificate {after['cert_sha256'][:16]}, TLS and settings "
          f"unchanged; events {len(before['events'])} -> {len(after['events'])}; telemetry at {newest}")
    return 0


def cmd_cleanup(a) -> int:
    """Revoke the fixture client (the bench keeps its real HA pairing)."""
    ids = [c["id"] for c in _get("/api/ha/status").get("clients", []) if c["name"] == FIXTURE_NAME]
    for cid in ids:
        r = _s().post(f"{BASE}/api/ha/revoke", headers={"X-API-Key": KEY}, json={"id": cid}, timeout=15)
        r.raise_for_status()
    if a.secret_file and os.path.exists(a.secret_file):
        os.unlink(a.secret_file)
    print(f"revoked {len(ids)} fixture client(s)")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("issue")
    p.add_argument("--secret-file", required=True)
    p = sub.add_parser("capture")
    p.add_argument("--out", required=True)
    p.add_argument("--secret-file")
    p = sub.add_parser("check")
    p.add_argument("--before", required=True)
    p.add_argument("--expect", choices=("migrated", "restored"), required=True)
    p.add_argument("--secret-file")
    p.add_argument("--out")
    p.add_argument("--telemetry-timeout", type=float, default=150)
    p = sub.add_parser("cleanup")
    p.add_argument("--secret-file")
    a = ap.parse_args(argv)
    return {"issue": cmd_issue, "capture": cmd_capture, "check": cmd_check, "cleanup": cmd_cleanup}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())

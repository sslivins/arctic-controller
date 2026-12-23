"""tests/upgrade/nvs_fixture.py: the continuity verdicts (#429)."""

import importlib.util
import json
import sys
from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "upgrade"))
_spec = importlib.util.spec_from_file_location("nvs_fixture", ROOT / "tests" / "upgrade" / "nvs_fixture.py")
nf = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(nf)


def _snap(**over):
    s = {
        "ha_paired": True,
        "ha_clients": [[7, "usb-migration-fixture", "read", 100]],
        "cert_sha256": "ab" * 32,
        "tls": {"has_certs": False},
        "settings": {"/api/preferences": {"device_name": "bench"}},
        "events": [["boot", 1, 2, 3, 0], ["fault", 4, 2, 9, 6]],
        "newest_sample": 50,
        "taken_unix": 60,
        "fixture_token_ok": True,
    }
    s.update(over)
    return s


def test_migrated_ok():
    after = _snap(events=[["boot", 70, 9, 1, 0]])
    assert nf.check(_snap(), after, "migrated") == []


def test_snapshot_read_back_from_json_matches_a_fresh_one():
    # The bench caught this: the saved snapshot comes back with lists, a fresh
    # capture may hold tuples. The same NVS must still compare equal.
    fresh = _snap(ha_clients=[(7, "usb-migration-fixture", "read", 100)], events=[("boot", 70, 9, 1, 0)])
    saved = json.loads(json.dumps(_snap()))
    assert nf.check(saved, fresh, "migrated") == []


@pytest.mark.parametrize("over, msg", [
    ({"ha_clients": []}, "ha_clients"),
    ({"cert_sha256": "cd" * 32}, "cert_sha256"),
    ({"settings": {"/api/preferences": {"device_name": "x"}}}, "settings"),
    ({"ha_paired": False}, "ha_paired"),
    ({"fixture_token_ok": False}, "token"),
])
def test_migrated_detects_lost_nvs(over, msg):
    after = _snap(events=[], **over)
    bad = nf.check(_snap(), after, "migrated")
    assert any(msg in b for b in bad), bad


def test_migrated_detects_history_not_erased():
    bad = nf.check(_snap(), _snap(), "migrated")
    assert any("not erased" in b for b in bad), bad


def test_restored_needs_the_old_events_back():
    assert nf.check(_snap(), _snap(events=_snap()["events"] + [["boot", 80, 5, 1, 0]]), "restored") == []
    bad = nf.check(_snap(), _snap(events=[["boot", 80, 5, 1, 0]]), "restored")
    assert any("missing" in b for b in bad), bad

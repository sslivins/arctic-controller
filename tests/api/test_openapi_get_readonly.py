"""No GET in the API changes state (#454 review: the fault report and the
dashboard only read with GET, so a GET must never be a write).

Driven from docs/openapi.yaml, which test_openapi_coverage keeps complete
against the routes the firmware registers. Every GET:
- takes no request body,
- has an operationId that names a read (get/list/search/stream),
- has a summary without a write verb,
- is in the reviewed list below, so a new GET fails here until someone has
  checked its handler only reads (add it to REVIEWED_GETS when it does).
"""

import re
from pathlib import Path

import pytest
import yaml

from test_openapi_coverage import _registered_operations

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
OPENAPI_SPEC = ROOT / "docs" / "openapi.yaml"

READ_ID = re.compile(r"^(get|list|search|stream)[A-Z]")
WRITE_WORDS = re.compile(   # a summary that starts with a write verb
    r"^\s*(set|change|update|create|delete|remove|reset|clear|start|stop|trigger|reboot|restart|"
    r"enable|disable|apply|save|write|erase|install|pair|unpair|inject|upload|flash)\b",
    re.IGNORECASE,
)

# Every GET, reviewed: its handler only reads. Notes for the ones that look
# like more than a read:
#   /api/ha/pair        reads the pairing window opened by POST /api/ha/pair
#   /api/ota/releases   asks GitHub for the latest release; changes nothing here
#   /api/screenshot     renders the current screen into a buffer it frees
#   /api/v1/events      WebSocket upgrade; the stream only sends state
#   /api/diagnostics/nvs-image  streams the boot snapshot from PSRAM; its only
#                       side effect is the settings_backup_downloaded audit event
#   /api/boot-evidence  copies the in-RAM boot record ring; no flash writes
REVIEWED_GETS = {
    "/api/health", "/api/status", "/api/time", "/api/time/config", "/api/location",
    "/api/location/search", "/api/weather", "/api/wifi", "/api/wifi/networks", "/api/info",
    "/api/notifications", "/api/ota/status", "/api/ota/releases", "/api/auth/config",
    "/api/auth/status", "/api/auth/apikey", "/api/tls/status", "/api/ha/status", "/api/ha/pair",
    "/api/heatpump/status", "/api/heatpump/catalog", "/api/heatpump/raw", "/api/heatpump/windows",
    "/api/heatpump/diagnostic", "/api/heatpump/temperature-history", "/api/heatpump/home-history",
    "/api/energy/daily", "/api/energy/runs", "/api/energy/totals", "/api/heatpump/errors",
    "/api/heatpump/advanced", "/api/heatpump/advanced/{id}", "/api/performance/config",
    "/api/events", "/api/heatpump/fault-captures", "/api/heatpump/fault-captures/{id}",
    "/api/display/brightness", "/api/preferences", "/api/logs", "/api/logs/persisted",
    "/api/logs/coredump", "/api/screenshot", "/api/v1/capabilities", "/api/v1/state",
    "/api/v1/diagnostics", "/api/v1/events", "/api/diagnostics/nvs-image", "/api/boot-evidence",
}


def _gets():
    spec = yaml.safe_load(OPENAPI_SPEC.read_text(encoding="utf-8"))
    return {path: item["get"] for path, item in spec["paths"].items() if "get" in item}


def _problems(gets: dict) -> list:
    problems = []
    for path, op in sorted(gets.items()):
        if "requestBody" in op:
            problems.append(f"{path}: GET with a request body")
        if not READ_ID.match(op.get("operationId") or ""):
            problems.append(f"{path}: operationId {op.get('operationId')!r} doesn't name a read")
        if WRITE_WORDS.search(op.get("summary") or ""):
            problems.append(f"{path}: summary {op.get('summary')!r} reads like a write")
    new = sorted(set(gets) - REVIEWED_GETS)
    gone = sorted(REVIEWED_GETS - set(gets))
    if new:
        problems.append(f"GETs not yet reviewed as read-only: {new}")
    if gone:
        problems.append(f"reviewed GETs no longer documented: {gone}")
    return problems


def test_every_get_is_reviewed_and_documented_as_a_read():
    problems = _problems(_gets())
    assert not problems, "\n".join(problems)


def test_a_state_changing_get_would_fail():
    gets = _gets()
    gets["/api/heatpump/reset"] = {"operationId": "resetHeatpump", "summary": "Reset the heat pump"}
    gets["/api/status"] = {**gets["/api/status"], "requestBody": {}}
    got = "\n".join(_problems(gets))
    for want in ("/api/heatpump/reset: operationId", "/api/heatpump/reset: summary",
                 "/api/status: GET with a request body", "not yet reviewed as read-only: ['/api/heatpump/reset']"):
        assert want in got, got


def test_every_registered_get_is_covered():
    """The firmware's GET routes are exactly the documented, reviewed ones."""
    registered = {path for path, method in _registered_operations() if method == "get"}
    assert registered <= set(_gets()), sorted(registered - set(_gets()))

"""Request-then-code pairing: the approver sees what a code grants.

A client files ``POST /api/v1/pair/request {name, scope}`` while a pairing
window is open. The device then shows who is asking, for what, and a fresh
code; ``/api/v1/pair`` grants exactly that request. With no request the window
grants the legacy default, "Home Assistant" with control (hass-macon today).
The tests read the screen's code through the test-firmware endpoint
``GET /api/test/ha-pairing-window``.
"""

import os
import sys
from pathlib import Path
from urllib.parse import urlsplit

import pytest
import requests
import urllib3
from requests.adapters import HTTPAdapter
from urllib3.util.retry import Retry

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ha_clients import empty_client_table  # noqa: E402

urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)

BASE_URL = os.environ.get("ARCTIC_URL", "http://arctic.local")
API_KEY = os.environ.get("ARCTIC_API_KEY", "")
_base_parts = urlsplit(BASE_URL)
HA_URL = os.environ.get("ARCTIC_HA_URL", f"https://{_base_parts.hostname}:8443")
WINDOW_SECONDS = 300
MAX_CLIENTS = 4

_session = requests.Session()
_session.headers["Connection"] = "close"
_session.mount("http://", HTTPAdapter(max_retries=Retry(total=3, backoff_factor=1)))
_session.mount("https://", HTTPAdapter(max_retries=Retry(total=3, backoff_factor=1)))
_session.verify = False


def _admin() -> dict[str, str]:
    return {"X-API-Key": API_KEY}


def _close_window() -> None:
    _session.delete(f"{BASE_URL}/api/ha/pair", headers=_admin(), timeout=10)


@pytest.fixture(autouse=True)
def _clean():
    _close_window()
    with empty_client_table(_session, BASE_URL):
        yield
        _close_window()
    _session.close()


def _open_window() -> str:
    response = _session.post(f"{BASE_URL}/api/test/ha-pairing-window", timeout=10)
    response.raise_for_status()
    return response.json()["code"]


def _window() -> dict:
    response = _session.get(f"{BASE_URL}/api/test/ha-pairing-window", timeout=10)
    response.raise_for_status()
    return response.json()


def _request(body: dict) -> requests.Response:
    return _session.post(f"{HA_URL}/api/v1/pair/request", json=body, timeout=10)


def _pair(body: dict) -> requests.Response:
    return _session.post(f"{HA_URL}/api/v1/pair", json=body, timeout=10)


def _status() -> dict:
    response = _session.get(f"{BASE_URL}/api/ha/status", headers=_admin(), timeout=10)
    response.raise_for_status()
    return response.json()


def _deny(headers: dict | None = None) -> requests.Response:
    return _session.post(
        f"{BASE_URL}/api/ha/pair/deny",
        headers=_admin() if headers is None else headers,
        timeout=10,
    )


def test_request_outside_a_pairing_window_is_refused():
    response = _request({"name": "Hub", "scope": "read"})
    assert response.status_code == 403
    assert _status()["pairing_state"] == "closed"


def test_open_window_shows_the_default_grant():
    _open_window()
    status = _status()
    assert status["pairing_state"] == "open"
    assert status["pairing_request"] == {
        "name": "Home Assistant",
        "scope": "control",
        "requested_scope": "control",
        "requester_ip": None,
        "replaces_existing": False,
    }
    assert "code" not in status


def test_request_reissues_the_code_and_restarts_the_window():
    before = _open_window()
    response = _request({"name": "BlackDiamondHub", "scope": "read"})
    assert response.status_code == 202
    body = response.json()
    assert body["status"] == "pending"
    assert (body["name"], body["scope"]) == ("BlackDiamondHub", "read")
    assert WINDOW_SECONDS - 5 <= body["expires_in_seconds"] <= WINDOW_SECONDS
    assert "code" not in body

    window = _window()
    assert window["state"] == "requested"
    assert window["code"] != before
    status = _status()
    assert status["pairing_state"] == "requested"
    request = status["pairing_request"]
    assert (request["name"], request["scope"]) == ("BlackDiamondHub", "read")
    assert request["requester_ip"]
    assert "code" not in status

    # The code read out before the request no longer works for anything.
    assert _pair({"code": before}).status_code == 401
    granted = _pair({"code": window["code"]})
    assert granted.status_code == 200
    assert (granted.json()["name"], granted.json()["scope"]) == ("BlackDiamondHub", "read")
    assert _status()["pairing_state"] == "closed"


def test_a_window_takes_only_one_request():
    _open_window()
    assert _request({"name": "Hub", "scope": "read"}).status_code == 202
    code = _window()["code"]
    second = _request({"name": "Intruder", "scope": "control"})
    assert second.status_code == 409
    assert _status()["pairing_request"]["name"] == "Hub"
    assert _window()["code"] == code


def test_claim_naming_another_client_or_scope_is_refused():
    _open_window()
    assert _request({"name": "Hub", "scope": "read"}).status_code == 202
    code = _window()["code"]
    assert _pair({"code": code, "name": "Other", "scope": "read"}).status_code == 403
    assert _pair({"code": code, "name": "Hub", "scope": "control"}).status_code == 403
    # Each mismatch is a failed attempt, like a wrong code.
    window = _status()
    assert window["pairing_state"] == "requested"
    granted = _pair({"code": code, "name": "hub", "scope": "read"})
    assert granted.status_code == 200
    assert granted.json()["name"] == "Hub"


def test_repeated_mismatches_close_the_window():
    _open_window()
    assert _request({"name": "Hub", "scope": "read"}).status_code == 202
    code = _window()["code"]
    statuses = [_pair({"code": code, "name": "Other"}).status_code for _ in range(5)]
    assert statuses == [403, 403, 403, 403, 429]
    assert _status()["pairing_state"] == "closed"
    assert _pair({"code": code}).status_code == 403


@pytest.mark.parametrize(
    "body",
    [
        {},
        {"name": "Hub"},
        {"scope": "read"},
        {"name": "", "scope": "read"},
        {"name": 'quote"', "scope": "read"},
        {"name": "x" * 33, "scope": "read"},
        {"name": "Hub", "scope": "admin"},
    ],
)
def test_request_validates_name_and_scope(body):
    _open_window()
    assert _request(body).status_code == 400
    # A bad request leaves the window waiting for a good one.
    assert _status()["pairing_state"] == "open"


def test_request_is_refused_when_every_slot_is_taken():
    for n in range(MAX_CLIENTS):
        _session.post(
            f"{BASE_URL}/api/test/ha-token", params={"name": f"Client {n}", "scope": "read"},
            timeout=10,
        ).raise_for_status()
    _open_window()
    assert _request({"name": "One too many", "scope": "read"}).status_code == 409
    # An existing name needs no free slot, and is flagged as a replacement.
    assert _request({"name": "client 0", "scope": "control"}).status_code == 202
    assert _status()["pairing_request"]["replaces_existing"] is True


def test_admin_can_deny_a_pending_request():
    assert _deny().status_code == 404
    _open_window()
    assert _deny().status_code == 404
    assert _request({"name": "Hub", "scope": "control"}).status_code == 202
    code = _window()["code"]
    assert _deny(headers={}).status_code == 401
    assert _deny().status_code == 200
    assert _status()["pairing_state"] == "closed"
    assert _pair({"code": code}).status_code == 403
    assert _status()["clients"] == []


def test_legacy_pairing_still_grants_home_assistant_control():
    code = _open_window()
    response = _pair({"code": code})
    assert response.status_code == 200
    body = response.json()
    assert (body["name"], body["scope"]) == ("Home Assistant", "control")
    assert len(body["token"]) == 64

"""Named, scoped integration clients (several paired consumers per controller).

Each pairing claims one named slot with a ``read`` or ``control`` scope. These
tests cover pairing with a name and scope, read-only enforcement on every
mutating integration endpoint, independent tokens per client, revoking one
client from the admin API and the legacy pairing request (no name or scope).
The request-then-code flow itself is in test_pairing_requests.py.
"""

import os
import uuid
from urllib.parse import urlsplit

import aiohttp
import pytest
import requests
import urllib3
from requests.adapters import HTTPAdapter
from urllib3.util.retry import Retry

urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)

BASE_URL = os.environ.get("ARCTIC_URL", "http://arctic.local")
API_KEY = os.environ.get("ARCTIC_API_KEY", "")
_base_parts = urlsplit(BASE_URL)
HA_URL = os.environ.get("ARCTIC_HA_URL", f"https://{_base_parts.hostname}:8443")
WS_URL = HA_URL.replace("https://", "wss://") + "/api/v1/events"
MAX_CLIENTS = 4

_session = requests.Session()
_session.headers["Connection"] = "close"
_session.mount("http://", HTTPAdapter(max_retries=Retry(total=3, backoff_factor=1)))
_session.mount("https://", HTTPAdapter(max_retries=Retry(total=3, backoff_factor=1)))
_session.verify = False


def _admin() -> dict[str, str]:
    return {"X-API-Key": API_KEY}


def _bearer(token: str) -> dict[str, str]:
    return {"Authorization": f"Bearer {token}"}


def _revoke_all() -> None:
    response = _session.delete(f"{BASE_URL}/api/test/ha-token", timeout=10)
    if response.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    response.raise_for_status()


def _close_window() -> None:
    _session.delete(f"{BASE_URL}/api/ha/pair", headers=_admin(), timeout=10)


@pytest.fixture(autouse=True)
def _clean_clients():
    _close_window()
    _revoke_all()
    yield
    _close_window()
    _revoke_all()
    _session.close()


def _issue(name: str | None = None, scope: str | None = None) -> dict:
    params = {}
    if name is not None:
        params["name"] = name
    if scope is not None:
        params["scope"] = scope
    response = _session.post(f"{BASE_URL}/api/test/ha-token", params=params, timeout=10)
    response.raise_for_status()
    data = response.json()
    assert len(data["token"]) == 64
    return data


def _open_window() -> str:
    response = _session.post(f"{BASE_URL}/api/test/ha-pairing-window", timeout=10)
    response.raise_for_status()
    return response.json()["code"]


def _request(name: str, scope: str) -> requests.Response:
    return _session.post(
        f"{HA_URL}/api/v1/pair/request", json={"name": name, "scope": scope}, timeout=10
    )


def _window_code() -> str:
    """The code the device screen shows now (reissued by a request)."""
    response = _session.get(f"{BASE_URL}/api/test/ha-pairing-window", timeout=10)
    response.raise_for_status()
    return response.json()["code"]


def _request_code(name: str, scope: str) -> str:
    """Open a window, file a request for name/scope, and read the new code."""
    _open_window()
    assert _request(name, scope).status_code == 202
    return _window_code()


def _pair(body: dict) -> requests.Response:
    return _session.post(f"{HA_URL}/api/v1/pair", json=body, timeout=10)


def _status() -> dict:
    response = _session.get(f"{BASE_URL}/api/ha/status", headers=_admin(), timeout=10)
    response.raise_for_status()
    return response.json()


def _state(token: str) -> requests.Response:
    return _session.get(f"{HA_URL}/api/v1/state", headers=_bearer(token), timeout=10)


def _mutations(token: str) -> list[tuple[str, requests.Response]]:
    headers = _bearer(token)

    def command(**fields) -> dict:
        return {"command_id": uuid.uuid4().hex, **fields}

    boot_id = _state(token).json()["boot_id"]
    return [
        ("power", _session.put(f"{HA_URL}/api/v1/control/power", headers=headers,
                               json=command(on=True), timeout=10)),
        ("mode", _session.put(f"{HA_URL}/api/v1/control/mode", headers=headers,
                              json=command(mode="hot_water"), timeout=10)),
        ("setpoint", _session.put(f"{HA_URL}/api/v1/control/setpoint", headers=headers,
                                  json=command(kind="hot_water", value=50), timeout=10)),
        ("restart", _session.post(f"{HA_URL}/api/v1/control/restart", headers=headers,
                                  json=command(boot_id=boot_id), timeout=10)),
        ("ota github", _session.post(f"{HA_URL}/api/ota/github", headers=headers,
                                     json={}, timeout=10)),
    ]


def test_pairing_with_a_name_and_scope_creates_that_client():
    code = _request_code("BlackDiamondHub", "read")
    response = _pair({"code": code, "name": "BlackDiamondHub", "scope": "read"})
    response.raise_for_status()
    data = response.json()
    assert data["name"] == "BlackDiamondHub"
    assert data["scope"] == "read"
    assert isinstance(data["client_id"], int)
    assert _state(data["token"]).status_code == 200

    status = _status()
    assert status["max_clients"] == MAX_CLIENTS
    clients = {client["name"]: client for client in status["clients"]}
    assert clients["BlackDiamondHub"]["scope"] == "read"
    assert clients["BlackDiamondHub"]["id"] == data["client_id"]
    assert "token" not in clients["BlackDiamondHub"]


def test_legacy_pairing_request_yields_the_home_assistant_control_client():
    code = _open_window()
    response = _pair({"code": code})
    response.raise_for_status()
    data = response.json()
    assert data["name"] == "Home Assistant"
    assert data["scope"] == "control"
    assert [(c["name"], c["scope"]) for c in _status()["clients"]] == [
        ("Home Assistant", "control")
    ]


def test_read_client_is_refused_every_mutating_endpoint():
    token = _issue("Hub", "read")["token"]
    for endpoint, response in _mutations(token):
        assert response.status_code == 403, endpoint
        assert response.json()["error"] == "Integration token is read-only", endpoint


def test_read_client_can_use_the_read_endpoints():
    token = _issue("Hub", "read")["token"]
    for path in ("/api/v1/state", "/api/v1/capabilities", "/api/v1/diagnostics"):
        response = _session.get(f"{HA_URL}{path}", headers=_bearer(token), timeout=10)
        assert response.status_code == 200, path


@pytest.mark.asyncio
async def test_read_client_can_open_the_event_stream():
    token = _issue("Hub", "read")["token"]
    identity = _session.get(f"{BASE_URL}/api/test/ha-identity", timeout=10)
    identity.raise_for_status()
    fingerprint = bytes.fromhex(identity.json()["sha256_fingerprint"])
    async with aiohttp.ClientSession() as session:
        websocket = await session.ws_connect(
            WS_URL,
            headers=_bearer(token),
            ssl=aiohttp.Fingerprint(fingerprint),
            timeout=10,
        )
        hello = await websocket.receive_json(timeout=5)
        snapshot = await websocket.receive_json(timeout=5)
        assert hello["type"] == "hello"
        assert snapshot["type"] == "snapshot"
        await websocket.close()


def test_control_client_is_not_refused_for_scope():
    token = _issue()["token"]
    response = _session.put(
        f"{HA_URL}/api/v1/control/power",
        headers=_bearer(token),
        json={"command_id": uuid.uuid4().hex},
        timeout=10,
    )
    # A malformed body proves the request got past the scope check.
    assert response.status_code in (400, 422)


def test_pairing_a_second_client_keeps_the_first():
    home_assistant = _issue()["token"]
    code = _request_code("Hub", "read")
    hub = _pair({"code": code, "name": "Hub", "scope": "read"})
    hub.raise_for_status()
    assert _state(home_assistant).status_code == 200
    assert _state(hub.json()["token"]).status_code == 200
    assert sorted(c["name"] for c in _status()["clients"]) == ["Home Assistant", "Hub"]


def test_re_pairing_a_name_replaces_only_that_client():
    home_assistant = _issue()["token"]
    first = _issue("Hub", "read")
    second = _issue("Hub", "control")
    assert _state(first["token"]).status_code == 401
    assert _state(second["token"]).status_code == 200
    assert _state(home_assistant).status_code == 200
    clients = {c["name"]: c for c in _status()["clients"]}
    assert clients["Hub"]["scope"] == "control"
    assert clients["Hub"]["id"] == second["client_id"] != first["client_id"]


def test_revoking_one_client_leaves_the_others():
    home_assistant = _issue()["token"]
    hub = _issue("Hub", "read")
    response = _session.post(
        f"{BASE_URL}/api/ha/revoke", headers=_admin(), json={"id": hub["client_id"]},
        timeout=10,
    )
    assert response.status_code == 200
    assert _state(hub["token"]).status_code == 401
    assert _state(home_assistant).status_code == 200
    assert [c["name"] for c in _status()["clients"]] == ["Home Assistant"]

    unknown = _session.post(
        f"{BASE_URL}/api/ha/revoke", headers=_admin(), json={"id": hub["client_id"]},
        timeout=10,
    )
    assert unknown.status_code == 404


def test_full_slots_refuse_a_new_name_at_request_time():
    issued = [_issue()] + [_issue(f"Client {n}", "read") for n in range(1, MAX_CLIENTS)]
    _open_window()
    refused = _request("One too many", "read")
    assert refused.status_code == 409
    assert _status()["pairing_state"] == "open"

    response = _session.post(
        f"{BASE_URL}/api/ha/revoke", headers=_admin(),
        json={"id": issued[-1]["client_id"]}, timeout=10,
    )
    assert response.status_code == 200
    assert _request("One too many", "read").status_code == 202
    accepted = _pair({"code": _window_code(), "name": "One too many", "scope": "read"})
    assert accepted.status_code == 200
    assert _state(issued[0]["token"]).status_code == 200


@pytest.mark.parametrize(
    "body",
    [
        {"name": "", "scope": "read"},
        {"name": "x" * 33, "scope": "read"},
        {"name": 'quote"', "scope": "read"},
        {"name": "Hub", "scope": "admin"},
        {"name": "Hub", "scope": "READ"},
        {"name": 5, "scope": "read"},
    ],
)
def test_pairing_rejects_invalid_names_and_scopes(body):
    code = _open_window()
    response = _pair({"code": code, **body})
    assert response.status_code == 400
    assert _status()["clients"] == []
    # A rejected request leaves the window open; claim it so later tests see
    # the device with no pairing window.
    assert _pair({"code": code}).status_code == 200


def test_admin_client_list_requires_authentication():
    assert _session.get(f"{BASE_URL}/api/ha/status", timeout=10).status_code == 401
    response = _session.post(f"{BASE_URL}/api/ha/revoke", json={"id": 1}, timeout=10)
    assert response.status_code == 401


# --- Approving a request from the web UI / admin API -------------------------
# An administrator already has full control, so the admin API shows the code a
# request reissued and offers the device screen's choices (Read-only, New Code,
# Deny). Unauthenticated callers and integration tokens never see the code.


def _pair_window(headers: dict | None = None) -> requests.Response:
    return _session.get(
        f"{BASE_URL}/api/ha/pair", headers=_admin() if headers is None else headers,
        timeout=10,
    )


def _pair_action(action: str, headers: dict | None = None) -> requests.Response:
    return _session.post(
        f"{BASE_URL}/api/ha/pair/{action}",
        headers=_admin() if headers is None else headers, timeout=10,
    )


def test_admin_sees_the_code_a_request_reissued():
    assert _pair_window().status_code == 404
    opened = _open_window()
    window = _pair_window()
    assert window.status_code == 200
    assert window.headers.get("Cache-Control") == "no-store"
    assert window.json()["code"] == opened
    assert window.json()["pairing_state"] == "open"

    assert _request("BlackDiamondHub", "control").status_code == 202
    window = _pair_window()
    assert window.status_code == 200
    body = window.json()
    assert body["code"] == _window_code() != opened
    assert body["pairing_state"] == "requested"
    assert body["generation"] == _status()["pairing_generation"]
    grant = body["pairing_request"]
    assert (grant["name"], grant["scope"], grant["requested_scope"]) == (
        "BlackDiamondHub", "control", "control")
    assert grant["requester_ip"]
    assert "code" not in _status()

    granted = _pair({"code": body["code"], "name": "BlackDiamondHub", "scope": "control"})
    assert granted.status_code == 200
    assert granted.json()["scope"] == "control"


def test_admin_can_grant_read_only_instead():
    code = _request_code("Hub", "control")
    response = _pair_action("downgrade")
    assert response.status_code == 200
    assert response.headers.get("Cache-Control") == "no-store"
    body = response.json()
    assert body["code"] == code
    assert (body["pairing_request"]["scope"], body["pairing_request"]["requested_scope"]) == (
        "read", "control")
    assert _status()["pairing_request"]["scope"] == "read"

    # The client still names the scope it asked for, and gets read-only.
    granted = _pair({"code": code, "name": "Hub", "scope": "control"})
    assert granted.status_code == 200
    assert granted.json()["scope"] == "read"
    token = granted.json()["token"]
    assert _session.put(
        f"{HA_URL}/api/v1/control/power", headers=_bearer(token),
        json={"command_id": uuid.uuid4().hex, "on": True}, timeout=10,
    ).status_code == 403


def test_admin_new_code_retires_the_old_one():
    old = _request_code("Hub", "read")
    generation = _status()["pairing_generation"]
    response = _pair_action("new-code")
    assert response.status_code == 200
    assert response.headers.get("Cache-Control") == "no-store"
    fresh = response.json()["code"]
    assert fresh != old
    assert fresh == _window_code()
    assert _status()["pairing_generation"] != generation
    assert _status()["pairing_request"]["name"] == "Hub"

    assert _pair({"code": old}).status_code == 401
    granted = _pair({"code": fresh, "name": "Hub", "scope": "read"})
    assert granted.status_code == 200
    assert (granted.json()["name"], granted.json()["scope"]) == ("Hub", "read")


def test_downgrade_and_new_code_need_a_pending_request():
    for action in ("downgrade", "new-code"):
        assert _pair_action(action).status_code == 404, action
    code = _open_window()
    for action in ("downgrade", "new-code"):
        assert _pair_action(action).status_code == 404, action
    # The default grant is untouched.
    assert _status()["pairing_request"]["scope"] == "control"
    assert _window_code() == code


def test_pairing_code_is_admin_only():
    hub = _issue("Hub", "control")["token"]
    _request_code("Client", "read")
    for headers in ({}, _bearer(hub), {"X-API-Key": "0" * 64}):
        assert _pair_window(headers).status_code == 401
        for action in ("downgrade", "new-code"):
            assert _pair_action(action, headers).status_code == 401, action
    # The integration server carries no admin routes.
    for headers in ({}, _bearer(hub)):
        response = _session.get(f"{HA_URL}/api/ha/pair", headers=headers, timeout=10)
        assert response.status_code in (401, 403, 404, 405)
        assert '"code"' not in response.text
    assert _status()["pairing_request"]["scope"] == "read"


def test_setup_window_code_is_not_exposed():
    response = _session.post(
        f"{BASE_URL}/api/test/ha-pairing-window", params={"purpose": "setup"}, timeout=10
    )
    response.raise_for_status()
    code = response.json()["code"]
    assert _status()["pairing_state"] == "setup"
    assert _pair_window().status_code == 404
    for action in ("downgrade", "new-code"):
        assert _pair_action(action).status_code == 404, action
    assert _window_code() == code
    assert _pair({"code": code}).status_code == 403


def test_status_says_when_a_code_expired():
    assert _status()["pairing_expired"] is False
    _request_code("Hub", "control")
    response = _session.post(
        f"{BASE_URL}/api/test/ha-pairing-window", params={"expire": "1"}, timeout=10
    )
    response.raise_for_status()
    assert response.json() == {"expired": True}
    status = _status()
    assert (status["pairing_state"], status["pairing_expired"]) == ("closed", True)
    assert _pair_window().status_code == 404

    # A new window clears it, and so does one that is cancelled.
    _open_window()
    assert _status()["pairing_expired"] is False
    _close_window()
    assert _status()["pairing_expired"] is False

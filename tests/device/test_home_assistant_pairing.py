"""Physical Home Assistant pairing-screen tests."""

import re
import sys
from pathlib import Path
from urllib.parse import urlsplit

import pytest

from device_client import DeviceClient

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ha_clients import empty_client_table  # noqa: E402


@pytest.fixture(autouse=True)
def _no_paired_clients(device: DeviceClient):
    """Run each test with no paired clients, then put back the ones found.

    Tests pair, replace and remove clients and assert exact client lists, so
    they start from an empty table. A shared controller may already have
    clients (the Home Assistant E2E suite's); those come back afterwards with
    their original tokens, and the device is never left with test clients.
    """
    device.session.delete(f"{device.base_url}/api/ha/pair", timeout=10)
    with empty_client_table(device.session, device.base_url):
        yield
        device.session.delete(f"{device.base_url}/api/ha/pair", timeout=10)


def _open_pairing_screen(device: DeviceClient) -> None:
    device.click(tag="settings")
    assert device.wait_for_screen("settings", timeout=5.0)
    device.click(tag="settings_home_assistant")
    assert device.wait_for_screen("home_assistant", timeout=5.0)
    assert device.wait_for_widget(tag="home_assistant_device_name", timeout=5.0)
    assert device.find_widget(text="Integrations") is not None


def test_pairing_screen_shows_identity_and_one_time_code(
    device: DeviceClient,
):
    _open_pairing_screen(device)

    device_name = device.find_widget(tag="home_assistant_device_name")
    assert device_name is not None
    assert device_name.text is not None
    assert re.fullmatch(
        r"Macon Heat Pump Controller [0-9A-F]{4}", device_name.text
    )

    device.click(tag="home_assistant_pair")
    code = device.find_widget(tag="home_assistant_code")
    countdown = device.find_widget(tag="home_assistant_countdown")
    assert code is not None
    assert code.text is not None
    assert re.fullmatch(r"\d{6}", code.text)
    assert countdown is not None
    assert countdown.text is not None
    assert re.search(r"\d+:\d{2}", countdown.text)


def test_leaving_pairing_screen_closes_window(device: DeviceClient):
    _open_pairing_screen(device)
    device.click(tag="home_assistant_pair")
    code = device.find_widget(tag="home_assistant_code")
    assert code is not None and code.text is not None

    device.click(tag="home_assistant_back")
    assert device.wait_for_screen("settings", timeout=5.0)

    host = urlsplit(device.base_url).hostname
    response = device.session.post(
        f"https://{host}:8443/api/v1/pair",
        json={"code": code.text},
        timeout=10,
    )
    assert response.status_code == 403


def test_controller_code_completes_pairing(device: DeviceClient):
    _open_pairing_screen(device)
    device.click(tag="home_assistant_pair")
    code = device.find_widget(tag="home_assistant_code")
    assert code is not None and code.text is not None

    host = urlsplit(device.base_url).hostname
    response = device.session.post(
        f"https://{host}:8443/api/v1/pair",
        json={"code": code.text},
        timeout=10,
    )
    response.raise_for_status()
    assert len(response.json()["token"]) == 64

    device.wait_until(
        "home_assistant status shows Paired",
        lambda: (w := device.find_widget(tag="home_assistant_status")) is not None
        and w.text == "Paired",
        timeout=5.0,
    )
    status = device.find_widget(tag="home_assistant_status")
    assert status is not None
    assert status.text == "Paired"


def _pair_two_clients(device: DeviceClient) -> None:
    device.session.delete(f"{device.base_url}/api/test/ha-token", timeout=10)
    device.session.post(f"{device.base_url}/api/test/ha-token", timeout=10).raise_for_status()
    device.session.post(
        f"{device.base_url}/api/test/ha-token",
        params={"name": "Hub", "scope": "read"},
        timeout=10,
    ).raise_for_status()


def _client_names(device: DeviceClient) -> list[str]:
    names = []
    for index in range(4):
        widget = device.find_widget(tag=f"home_assistant_client_name_{index}")
        if widget is not None:
            names.append(widget.text)
    return names


def _api_client_names(device: DeviceClient) -> list[str]:
    status = device.session.get(f"{device.base_url}/api/ha/status", timeout=10).json()
    return [client["name"] for client in status["clients"]]


def test_screen_lists_paired_clients(device: DeviceClient):
    _pair_two_clients(device)
    _open_pairing_screen(device)
    device.wait_until(
        "both clients listed",
        lambda: _client_names(device) == ["Home Assistant", "Hub"],
        timeout=5.0,
    )
    assert device.find_widget(text="PAIRED CLIENTS") is not None
    # Never used yet: the scope and "never used".
    assert _text(device, "home_assistant_client_detail_0") == "Control \u00b7 never used"
    assert _text(device, "home_assistant_client_detail_1") == "Read-only \u00b7 never used"
    for index in range(2):
        assert device.find_widget(tag=f"home_assistant_client_remove_{index}") is not None
    assert device.find_widget(tag="home_assistant_client_remove_2") is None
    assert device.find_widget(text="Pair a new integration") is not None
    # Once paired, the list says it all.
    assert device.find_widget(tag="home_assistant_description") is None


def test_remove_client_asks_first(device: DeviceClient):
    _pair_two_clients(device)
    _open_pairing_screen(device)
    device.wait_until(
        "both clients listed",
        lambda: _client_names(device) == ["Home Assistant", "Hub"],
        timeout=5.0,
    )

    device.click(tag="home_assistant_client_remove_1")
    assert device.wait_for_widget(tag="home_assistant_remove_panel", timeout=5.0)
    assert device.find_widget(text="Remove Hub?") is not None
    assert device.find_widget(text="It stops working until it is paired again.") is not None
    device.click(tag="home_assistant_remove_cancel")
    device.wait_until(
        "confirmation dismissed",
        lambda: device.find_widget(tag="home_assistant_remove_panel") is None,
        timeout=5.0,
    )
    assert _api_client_names(device) == ["Home Assistant", "Hub"]

    device.click(tag="home_assistant_client_remove_1")
    assert device.wait_for_widget(tag="home_assistant_remove_confirm", timeout=5.0)
    device.click(tag="home_assistant_remove_confirm")
    device.wait_until(
        "Hub removed from the list",
        lambda: _client_names(device) == ["Home Assistant"],
        timeout=5.0,
    )
    assert device.find_widget(tag="home_assistant_remove_panel") is None
    assert _api_client_names(device) == ["Home Assistant"]


def test_client_removed_on_the_web_leaves_the_screen(device: DeviceClient):
    """The web's remove (POST /api/ha/revoke {"id"}) reaches the screen, and
    takes down a confirmation open for that client."""
    _pair_two_clients(device)
    _open_pairing_screen(device)
    device.wait_until(
        "both clients listed",
        lambda: _client_names(device) == ["Home Assistant", "Hub"],
        timeout=5.0,
    )
    device.click(tag="home_assistant_client_remove_1")
    assert device.wait_for_widget(tag="home_assistant_remove_panel", timeout=5.0)

    status = device.session.get(f"{device.base_url}/api/ha/status", timeout=10).json()
    hub = next(client for client in status["clients"] if client["name"] == "Hub")
    device.session.post(
        f"{device.base_url}/api/ha/revoke", json={"id": hub["id"]}, timeout=10
    ).raise_for_status()
    device.wait_until(
        "screen follows the web",
        lambda: _client_names(device) == ["Home Assistant"]
        and device.find_widget(tag="home_assistant_remove_panel") is None,
        timeout=5.0,
    )


def test_expired_code_offers_a_new_one(device: DeviceClient):
    _open_pairing_screen(device)
    device.click(tag="home_assistant_pair")
    old = _text(device, "home_assistant_code")
    assert old
    device.session.post(
        f"{device.base_url}/api/test/ha-pairing-window",
        params={"expire": "1"},
        timeout=10,
    ).raise_for_status()
    _wait_text(device, "home_assistant_expired", "Code expired")
    assert device.find_widget(tag="home_assistant_code") is None
    assert device.find_widget(text="Get a new code") is not None

    device.click(tag="home_assistant_pair")
    fresh = _text(device, "home_assistant_code")
    assert fresh and fresh != old
    assert device.find_widget(tag="home_assistant_expired") is None


def _text(device: DeviceClient, tag: str) -> str | None:
    widget = device.find_widget(tag=tag)
    return widget.text if widget is not None else None


def _wait_text(device: DeviceClient, tag: str, text: str) -> None:
    device.wait_until(
        f"{tag} reads {text!r}", lambda: _text(device, tag) == text, timeout=5.0
    )


def _file_request(device: DeviceClient, name: str, scope: str) -> str:
    """Files a client request as POST /api/v1/pair/request would and returns
    the code the screen must now show."""
    response = device.session.post(
        f"{device.base_url}/api/test/ha-pairing-request",
        params={"name": name, "scope": scope, "ip": "192.0.2.44"},
        timeout=10,
    )
    response.raise_for_status()
    return response.json()["code"]


def test_open_window_shows_what_the_code_grants(device: DeviceClient):
    _open_pairing_screen(device)
    device.click(tag="home_assistant_pair")
    assert _text(device, "home_assistant_grant") == (
        "This code grants Home Assistant: Control"
    )
    assert _text(device, "home_assistant_description") == (
        "Enter this code in Home Assistant. Pairing closes after one successful claim."
    )
    assert device.find_widget(tag="home_assistant_requester") is None
    assert device.find_widget(tag="home_assistant_read_only") is None
    assert device.find_widget(tag="home_assistant_new_code") is None
    # Without a request the status lines and code label stay.
    assert device.find_widget(tag="home_assistant_status") is not None
    assert device.find_widget(tag="home_assistant_device_name") is not None
    assert device.find_widget(text="One-time pairing code") is not None


def test_request_shows_requester_and_a_new_code(device: DeviceClient):
    device.session.delete(f"{device.base_url}/api/test/ha-token", timeout=10)
    device.session.post(
        f"{device.base_url}/api/test/ha-token",
        params={"name": "Hub", "scope": "read"},
        timeout=10,
    ).raise_for_status()
    _open_pairing_screen(device)
    device.click(tag="home_assistant_pair")
    first = _text(device, "home_assistant_code")

    code = _file_request(device, "Hub", "control")
    assert code != first
    _wait_text(device, "home_assistant_grant", "Hub is asking for control access")
    _wait_text(device, "home_assistant_code", code)
    assert _text(device, "home_assistant_requester") == "From 192.0.2.44"
    assert _text(device, "home_assistant_replaces") == (
        "Replaces Hub (Read-only)"
    )
    assert _text(device, "home_assistant_description") == (
        "Enter this code in Hub. Pairing closes after one successful claim."
    )
    assert device.find_widget(text="Deny") is not None

    # Reads like the web panel: request, from, replaces, hint, code, expiry.
    # The paired status, client list and device name step aside for it.
    for tag in ("home_assistant_status", "home_assistant_clients",
                "home_assistant_clients_header", "home_assistant_client_name_0",
                "home_assistant_device_name"):
        assert device.find_widget(tag=tag) is None, tag
    assert device.find_widget(text="One-time pairing code") is None
    order = ("home_assistant_grant", "home_assistant_requester",
             "home_assistant_replaces", "home_assistant_description",
             "home_assistant_code", "home_assistant_countdown")

    def in_order() -> bool:
        widgets = [device.find_widget(tag=tag) for tag in order]
        if any(widget is None for widget in widgets):
            return False
        tops = [widget.y for widget in widgets]
        return tops == sorted(tops) and len(set(tops)) == len(tops)

    device.wait_until("request card in web-panel order", in_order, timeout=5.0)

    # The new-code button sits beside the countdown, not on a row of its own.
    countdown = device.find_widget(tag="home_assistant_countdown")
    new_code = device.find_widget(tag="home_assistant_new_code")
    assert countdown is not None and new_code is not None
    assert new_code.x > countdown.x + countdown.w - 1
    assert new_code.y < countdown.y + countdown.h and countdown.y < new_code.y + new_code.h
    assert new_code.w >= 44 and new_code.h >= 44

    device.click(tag="home_assistant_new_code")
    fresh = _text(device, "home_assistant_code")
    assert fresh and fresh != code

    device.click(tag="home_assistant_read_only")
    _wait_text(
        device,
        "home_assistant_grant",
        "Hub asked for control. It will get read-only access.",
    )
    assert device.find_widget(tag="home_assistant_read_only") is None

    host = urlsplit(device.base_url).hostname
    # The code it replaced no longer pairs.
    assert device.session.post(
        f"https://{host}:8443/api/v1/pair",
        json={"code": code, "name": "Hub", "scope": "control"},
        timeout=10,
    ).status_code == 401
    response = device.session.post(
        f"https://{host}:8443/api/v1/pair",
        json={"code": fresh, "name": "Hub", "scope": "control"},
        timeout=10,
    )
    response.raise_for_status()
    assert (response.json()["name"], response.json()["scope"]) == ("Hub", "read")


def test_deny_closes_the_window(device: DeviceClient):
    _open_pairing_screen(device)
    code = _file_request(device, "Hub", "read")
    # The request opened the window; the screen picks it up on its own.
    _wait_text(device, "home_assistant_code", code)
    _wait_text(device, "home_assistant_grant", "Hub is asking for read-only access")

    device.click(tag="home_assistant_pair")
    device.wait_until(
        "pairing code hidden",
        lambda: device.find_widget(tag="home_assistant_code") is None,
        timeout=5.0,
    )
    assert device.find_widget(tag="home_assistant_status") is not None
    assert device.find_widget(tag="home_assistant_device_name") is not None
    host = urlsplit(device.base_url).hostname
    response = device.session.post(
        f"https://{host}:8443/api/v1/pair", json={"code": code}, timeout=10
    )
    assert response.status_code == 403

def test_admin_actions_update_the_screen(device: DeviceClient):
    """New Code and Grant Read-only Instead from the web UI (admin API) act on
    the same window the screen shows, so the screen follows them."""
    device.session.delete(f"{device.base_url}/api/test/ha-token", timeout=10)
    _open_pairing_screen(device)
    code = _file_request(device, "Hub", "control")
    _wait_text(device, "home_assistant_code", code)

    response = device.session.post(f"{device.base_url}/api/ha/pair/new-code", timeout=10)
    response.raise_for_status()
    fresh = response.json()["code"]
    assert fresh != code
    _wait_text(device, "home_assistant_code", fresh)

    response = device.session.post(f"{device.base_url}/api/ha/pair/downgrade", timeout=10)
    response.raise_for_status()
    assert response.json()["code"] == fresh
    _wait_text(
        device,
        "home_assistant_grant",
        "Hub asked for control. It will get read-only access.",
    )
    device.wait_until(
        "read-only button hidden",
        lambda: device.find_widget(tag="home_assistant_read_only") is None,
        timeout=5.0,
    )

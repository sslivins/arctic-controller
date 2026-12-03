"""Physical Home Assistant pairing-screen tests."""

import re
from urllib.parse import urlsplit

import pytest

from device_client import DeviceClient


@pytest.fixture(autouse=True)
def _revoke_integration_token(device: DeviceClient):
    """Leave the controller unpaired after each test.

    Several tests pair the controller (issuing an integration token). Without
    cleanup the device is left in a "Paired" state, which misrepresents a fresh device on the next boot/CI run.
    """
    yield
    try:
        device.session.delete(f"{device.base_url}/api/ha/pair", timeout=10)
        device.session.delete(f"{device.base_url}/api/test/ha-token", timeout=10)
    except Exception:
        pass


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


def test_screen_lists_paired_clients_without_revoke(device: DeviceClient):
    """The screen lists each paired client and its scope but offers no revoke:
    one tap must not cut Home Assistant off (revoke lives in the web UI)."""
    device.session.delete(f"{device.base_url}/api/test/ha-token", timeout=10)
    device.session.post(f"{device.base_url}/api/test/ha-token", timeout=10)
    device.session.post(
        f"{device.base_url}/api/test/ha-token",
        params={"name": "Hub", "scope": "read"},
        timeout=10,
    )
    _open_pairing_screen(device)
    device.wait_until(
        "home_assistant_clients lists both clients",
        lambda: (w := device.find_widget(tag="home_assistant_clients")) is not None
        and w.text == "Home Assistant - Control\nHub - Read-only",
        timeout=5.0,
    )
    assert device.find_widget(tag="home_assistant_revoke") is None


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

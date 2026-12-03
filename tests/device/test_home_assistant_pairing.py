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
        device.session.delete(f"{device.base_url}/api/test/ha-token", timeout=10)
    except Exception:
        pass


def _open_pairing_screen(device: DeviceClient) -> None:
    device.click(tag="settings")
    assert device.wait_for_screen("settings", timeout=5.0)
    device.click(tag="settings_home_assistant")
    assert device.wait_for_screen("home_assistant", timeout=5.0)
    assert device.wait_for_widget(tag="home_assistant_device_name", timeout=5.0)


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

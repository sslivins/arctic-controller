"""Web UI Integrations page: approving a client's pairing request.

An administrator gets the same panel as the controller's screen: who is
asking, for what, from where, which client it replaces, the reissued code and
the New Code / Grant Read-only Instead / Deny choices. Both act on the same
pairing window, so a change made on one shows up on the other.
"""

import os

import pytest
import requests
import urllib3
from playwright.sync_api import Page, expect

urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)

API_KEY = os.environ.get("ARCTIC_API_KEY", "")
CLIENT = "Web Test Hub"


def open_settings(page: Page, section: str):
    page.locator('button[aria-label="Settings"]').click()
    page.locator(".settings-nav .nav-link", has_text=section).click()
    page.locator(".settings-nav .nav-link.active", has_text=section).wait_for()
    page.locator(".settings-layout .spinner").wait_for(state="detached", timeout=30000)


@pytest.fixture
def api(base_url: str):
    session = requests.Session()
    session.verify = False
    session.headers["X-API-Key"] = API_KEY
    session.delete(f"{base_url}/api/ha/pair", timeout=10)
    yield session
    session.delete(f"{base_url}/api/ha/pair", timeout=10)
    status = session.get(f"{base_url}/api/ha/status", timeout=10).json()
    for client in status.get("clients", []):
        if client["name"] == CLIENT:
            session.post(f"{base_url}/api/ha/revoke", json={"id": client["id"]}, timeout=10)
    session.close()


def _screen_code(api: requests.Session, base_url: str) -> str:
    """The code the controller's screen shows now."""
    response = api.get(f"{base_url}/api/test/ha-pairing-window", timeout=10)
    if response.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    response.raise_for_status()
    return response.json()["code"]


def test_pending_request_panel_matches_the_device(dashboard_page: Page, base_url: str, api):
    # An existing read-only client of the same name, so the request replaces it.
    issued = api.post(f"{base_url}/api/test/ha-token",
                      params={"name": CLIENT, "scope": "read"}, timeout=10)
    if issued.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    issued.raise_for_status()
    api.post(f"{base_url}/api/test/ha-pairing-request",
             params={"name": CLIENT, "scope": "control", "ip": "192.0.2.77"},
             timeout=10).raise_for_status()

    open_settings(dashboard_page, "Integrations")
    panel = dashboard_page.locator("[data-ha-request]")
    expect(panel).to_be_visible(timeout=10000)
    expect(panel.locator("[data-ha-request-grant]")).to_have_text(
        f"{CLIENT} is asking for control access")
    expect(panel.locator("[data-ha-request-from]")).to_have_text("From 192.0.2.77")
    expect(panel.locator("[data-ha-request-replaces]")).to_have_text(
        f"Replaces {CLIENT} (Read-only)")
    expect(panel.locator("[data-ha-request-hint]")).to_contain_text(
        f"Enter this code in {CLIENT}.")
    code = panel.locator("[data-ha-code]")
    expect(code).to_have_text(_screen_code(api, base_url))
    for label in ("New Code", "Grant Read-only Instead", "Deny"):
        expect(panel.get_by_role("button", name=label)).to_be_visible()

    # New Code: the page shows the code the controller's screen now shows.
    old = code.inner_text()
    with dashboard_page.expect_response("**/api/ha/pair/new-code"):
        panel.get_by_role("button", name="New Code").click()
    fresh = _screen_code(api, base_url)
    assert fresh != old
    expect(code).to_have_text(fresh)

    # Grant Read-only Instead: same code, downgraded grant, button gone.
    with dashboard_page.expect_response("**/api/ha/pair/downgrade"):
        panel.get_by_role("button", name="Grant Read-only Instead").click()
    expect(panel.locator("[data-ha-request-grant]")).to_have_text(
        f"{CLIENT} asked for control. It will get read-only access.")
    expect(panel.get_by_role("button", name="Grant Read-only Instead")).to_have_count(0)
    expect(code).to_have_text(fresh)
    assert api.get(f"{base_url}/api/ha/status", timeout=10).json()[
        "pairing_request"]["scope"] == "read"

    # A new code issued elsewhere (the controller's screen) reaches the page.
    reissued = api.post(f"{base_url}/api/ha/pair/new-code", timeout=10)
    reissued.raise_for_status()
    expect(code).to_have_text(reissued.json()["code"], timeout=10000)

    with dashboard_page.expect_response("**/api/ha/pair/deny"):
        panel.get_by_role("button", name="Deny").click()
    expect(panel).to_have_count(0)
    assert api.get(f"{base_url}/api/ha/status", timeout=10).json()[
        "pairing_state"] == "closed"


def test_window_opened_on_the_controller_shows_its_code(dashboard_page: Page, base_url: str, api):
    opened = api.post(f"{base_url}/api/test/ha-pairing-window", timeout=10)
    if opened.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    opened.raise_for_status()
    open_settings(dashboard_page, "Integrations")
    expect(dashboard_page.get_by_text("Pairing is active.")).to_be_visible(timeout=10000)
    expect(dashboard_page.get_by_text(opened.json()["code"], exact=True)).to_be_visible()

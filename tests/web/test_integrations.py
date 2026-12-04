"""Web UI Integrations page: pairing requests, the code and paired clients.

An administrator gets the same panel as the controller's screen: who is
asking, for what, from where, which client it replaces, the reissued code (click
to copy), "Expires in" with a New code link and the Grant Read-only Instead /
Deny choices. Both act on the same pairing window, so a change made on one
shows up on the other. Paired clients are removed one at a time from their row
(with a confirmation), or all at once from the "Remove all…" link.
"""

import datetime as dt
import os
import re
import sys
from pathlib import Path

import pytest
import requests
import urllib3
from playwright.sync_api import Page, expect

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ha_clients import empty_client_table  # noqa: E402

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
    """Admin API session; the test runs with no paired clients and the ones
    already on the controller come back afterwards."""
    session = requests.Session()
    session.verify = False
    session.headers["X-API-Key"] = API_KEY
    session.delete(f"{base_url}/api/ha/pair", timeout=10)
    with empty_client_table(session, base_url):
        yield session
        session.delete(f"{base_url}/api/ha/pair", timeout=10)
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
    for label in ("Grant Read-only Instead", "Deny"):
        expect(panel.get_by_role("button", name=label, exact=True)).to_be_visible()
    # No full-width New Code / text "Copy code" buttons: only the small copy
    # icon beside the code remains.
    expect(panel.get_by_role("button", name="New Code", exact=True)).to_have_count(0)
    expect(panel.locator(".btn-row button")).to_have_count(2)
    copy_icon = panel.locator(".ha-code-row .ha-copy")
    expect(copy_icon).to_have_attribute("aria-label", "Copy code")
    # The client list steps aside while a request is pending.
    expect(dashboard_page.locator(".ha-clients")).to_have_count(0)

    # New code (beside the expiry): the page shows the code the controller's
    # screen now shows.
    old = code.inner_text()
    with dashboard_page.expect_response("**/api/ha/pair/new-code"):
        panel.locator(".ha-expiry").get_by_role("button", name="↻ New code").click()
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


# Records what the page copies, whichever path it takes: the Clipboard API
# (secure contexts only) or the textarea + execCommand("copy") fallback that a
# plain-HTTP dashboard uses. With ``works`` false both refuse.
_STUB_CLIPBOARD = """works => {
  window.__copied = [];
  Object.defineProperty(navigator, "clipboard", { configurable: true, value: {
    writeText: text => works ? (window.__copied.push(text), Promise.resolve())
                             : Promise.reject(new Error("denied")) } });
  document.execCommand = command => {
    if (!works || command !== "copy") return false;
    const area = document.querySelector("body > textarea[readonly]");
    window.__copied.push(area ? area.value : "");
    return true;
  };
}"""


def _open_window_on_page(page: Page, api, base_url: str) -> str:
    opened = api.post(f"{base_url}/api/test/ha-pairing-window", timeout=10)
    if opened.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    opened.raise_for_status()
    open_settings(page, "Integrations")
    code = opened.json()["code"]
    expect(page.locator("[data-ha-code]")).to_have_text(code, timeout=10000)
    return code


def test_clicking_the_code_copies_it(dashboard_page: Page, base_url: str, api):
    code = _open_window_on_page(dashboard_page, api, base_url)
    dashboard_page.evaluate(_STUB_CLIPBOARD, True)
    code_button = dashboard_page.locator("[data-ha-code]")
    expect(code_button).to_have_attribute("title", "Click to copy")
    assert code_button.evaluate("el => getComputedStyle(el).cursor") == "pointer"

    code_button.click()
    tip = dashboard_page.locator("[data-ha-copied]")
    expect(tip).to_have_text("Copied")
    expect(tip).to_have_class(re.compile(r"\bshow\b"))
    assert dashboard_page.evaluate("window.__copied") == [code]

    # The icon beside it, from the keyboard.
    copy_icon = dashboard_page.get_by_role("button", name="Copy code", exact=True)
    copy_icon.focus()
    dashboard_page.keyboard.press("Enter")
    dashboard_page.wait_for_function("window.__copied.length === 2")
    assert dashboard_page.evaluate("window.__copied") == [code, code]


def test_code_is_selected_when_copying_is_refused(dashboard_page: Page, base_url: str, api):
    code = _open_window_on_page(dashboard_page, api, base_url)
    dashboard_page.evaluate(_STUB_CLIPBOARD, False)
    dashboard_page.locator("[data-ha-code]").click()
    dashboard_page.wait_for_function(
        "code => window.getSelection().toString().trim() === code", arg=code)
    expect(dashboard_page.locator("[data-ha-copied]")).not_to_have_class(re.compile(r"\bshow\b"))
    expect(dashboard_page.get_by_text("Press Ctrl+C to copy the selected code")).to_be_visible()


def test_expired_code_offers_a_new_one(dashboard_page: Page, base_url: str, api):
    old = _open_window_on_page(dashboard_page, api, base_url)
    api.post(f"{base_url}/api/test/ha-pairing-window", params={"expire": "1"},
             timeout=10).raise_for_status()
    expired = dashboard_page.locator("[data-ha-expired]")
    expect(expired).to_contain_text("Code expired", timeout=10000)
    expect(dashboard_page.locator("[data-ha-code]")).to_have_count(0)
    with dashboard_page.expect_response(
            lambda r: r.url.endswith("/api/ha/pair") and r.request.method == "POST"):
        dashboard_page.get_by_role("button", name="Get a new code", exact=True).click()
    code = dashboard_page.locator("[data-ha-code]")
    expect(code).to_have_text(re.compile(r"^\d{6}$"))
    assert code.inner_text() != old
    expect(expired).to_have_count(0)


def _confirm_dialog(page: Page):
    dialog = page.locator("#overlay .confirm-dialog")
    page.wait_for_function(
        "() => document.querySelector('#overlay .confirm-dialog')?.checkVisibility() === true")
    return dialog


def test_remove_one_client_from_its_row(dashboard_page: Page, base_url: str, api):
    issued = api.post(f"{base_url}/api/test/ha-token",
                      params={"name": CLIENT, "scope": "read"}, timeout=10)
    if issued.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    issued.raise_for_status()
    api.post(f"{base_url}/api/test/ha-token",
             params={"name": "Other Hub", "scope": "control"}, timeout=10).raise_for_status()
    try:
        open_settings(dashboard_page, "Integrations")
        rows = dashboard_page.locator(".ha-clients tbody tr")
        expect(rows).to_have_count(2, timeout=10000)
        row = rows.filter(has_text=CLIENT)
        expect(row.locator("[data-ha-last-used]")).to_have_text("Never")
        expect(dashboard_page.get_by_role("button", name="Pair a new integration")).to_be_visible()
        remove = row.get_by_role("button", name=f"Remove {CLIENT}")

        # Cancel keeps it.
        remove.click()
        dialog = _confirm_dialog(dashboard_page)
        expect(dialog.locator("#ask-title")).to_have_text(f"Remove {CLIENT}?")
        expect(dialog.locator("#ask-msg")).to_have_text("It stops working until it is paired again.")
        dialog.get_by_role("button", name="Cancel").click()
        expect(dashboard_page.locator("#overlay")).to_have_count(0)
        expect(rows).to_have_count(2)

        remove.click()
        dialog = _confirm_dialog(dashboard_page)
        with dashboard_page.expect_response("**/api/ha/revoke"):
            dialog.get_by_role("button", name="Remove", exact=True).click()
        expect(rows).to_have_count(1)
        expect(rows.first).to_contain_text("Other Hub")
        names = [c["name"] for c in api.get(f"{base_url}/api/ha/status", timeout=10).json()["clients"]]
        assert names == ["Other Hub"]

        # A client removed elsewhere (the controller's screen) leaves the page.
        other = api.get(f"{base_url}/api/ha/status", timeout=10).json()["clients"][0]
        api.post(f"{base_url}/api/ha/revoke", json={"id": other["id"]}, timeout=10).raise_for_status()
        expect(dashboard_page.locator(".ha-clients")).to_have_count(0, timeout=10000)
    finally:
        api.delete(f"{base_url}/api/test/ha-token", timeout=10)


def test_remove_all_link(dashboard_page: Page, base_url: str, api):
    issued = api.post(f"{base_url}/api/test/ha-token",
                      params={"name": CLIENT, "scope": "read"}, timeout=10)
    if issued.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    issued.raise_for_status()
    try:
        open_settings(dashboard_page, "Integrations")
        link = dashboard_page.locator(".link-btn.danger", has_text="Remove all…")
        expect(link).to_be_visible(timeout=10000)
        link.click()
        dialog = _confirm_dialog(dashboard_page)
        expect(dialog.locator("#ask-title")).to_have_text("Remove all integrations?")
        with dashboard_page.expect_response("**/api/ha/revoke"):
            dialog.get_by_role("button", name="Remove all", exact=True).click()
        expect(dashboard_page.locator(".ha-clients")).to_have_count(0)
        expect(link).to_have_count(0)
        assert api.get(f"{base_url}/api/ha/status", timeout=10).json()["clients"] == []
    finally:
        api.delete(f"{base_url}/api/test/ha-token", timeout=10)

@pytest.mark.browser_context_args(timezone_id="America/Los_Angeles")
def test_paired_time_uses_the_controller_clock(controller_zone, base_url: str, api):
    """The browser is in Los Angeles and the controller in Tokyo: "Paired"
    reads like the header clock (Tokyo), not the browser's zone."""
    issued = api.post(f"{base_url}/api/test/ha-token",
                      params={"name": CLIENT, "scope": "read"}, timeout=10)
    if issued.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    issued.raise_for_status()
    try:
        client = next(c for c in api.get(f"{base_url}/api/ha/status", timeout=10).json()["clients"]
                      if c["name"] == CLIENT)
        page = controller_zone("JST-9")
        open_settings(page, "Integrations")
        row = page.locator("[data-ha-client]", has=page.locator("strong", has_text=CLIENT))
        expect(row).to_have_count(1, timeout=10000)

        at = dt.datetime.fromtimestamp(client["created_at"], dt.timezone(dt.timedelta(hours=9)))
        day = f"{at:%b} {at.day}"
        expected = {f"{day}, {at.hour:02}:{at.minute:02}",
                    f"{day}, {at.hour % 12 or 12}:{at.minute:02} {'AM' if at.hour < 12 else 'PM'}"}
        assert row.locator("td").nth(2).inner_text() in expected
    finally:
        api.delete(f"{base_url}/api/test/ha-token", timeout=10)

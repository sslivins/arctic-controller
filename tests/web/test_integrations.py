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
from urllib.parse import urlsplit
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
    expect(code_button).to_have_css("cursor", "pointer")

    code_button.click()
    tip = dashboard_page.locator("[data-ha-copied]")
    expect(tip).to_have_text("Copied")
    expect(tip).to_have_class(re.compile(r"\bshow\b"))
    assert dashboard_page.evaluate("window.__copied") == [code]
    # A redraw while "Copied" shows (a status poll, a navigation finishing)
    # keeps it on screen.
    dashboard_page.evaluate("render()")
    expect(dashboard_page.locator("[data-ha-copied]")).to_have_text("Copied")
    expect(dashboard_page.locator("[data-ha-copied]")).to_have_class(re.compile(r"\bshow\b"))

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

    # A redraw while the code is the same keeps it selected for Ctrl+C...
    selected = "code => window.getSelection().toString().trim() === code"
    dashboard_page.evaluate("render()")
    assert dashboard_page.evaluate(selected, code)
    # ...but a code the user has deselected isn't selected again.
    dashboard_page.evaluate("window.getSelection().removeAllRanges(); render()")
    assert dashboard_page.evaluate("window.getSelection().toString()") == ""


def test_copied_does_not_carry_over_to_a_new_code(dashboard_page: Page, base_url: str, api):
    """"Copied" belongs to the code that was copied: a new code issued while
    it shows comes up without it, and a copy that finishes after the code
    changed doesn't put "Copied" beside the new one."""
    page = dashboard_page
    # The page's clock is paused at a fixed time before anything is copied,
    # so "Copied" can't time out on its own.
    start = dt.datetime.now(dt.timezone.utc)
    page.clock.install(time=start)
    page.reload(wait_until="domcontentloaded")
    page.wait_for_selector(".hp-status:not(.loading)", timeout=15000)
    page.clock.pause_at(start + dt.timedelta(minutes=5))
    # A pending request has "↻ New code" beside the expiry.
    requested = api.post(f"{base_url}/api/test/ha-pairing-request",
                         params={"name": CLIENT, "scope": "read", "ip": "192.0.2.77"}, timeout=10)
    if requested.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    requested.raise_for_status()
    open_settings(page, "Integrations")
    code = _screen_code(api, base_url)
    expect(page.locator("[data-ha-code]")).to_have_text(code, timeout=10000)
    page.evaluate(_STUB_CLIPBOARD, True)
    page.locator("[data-ha-code]").click()
    tip = page.locator("[data-ha-copied]")
    expect(tip).to_have_class(re.compile(r"\bshow\b"))

    def new_code(previous):
        with page.expect_response("**/api/ha/pair/new-code"):
            page.locator(".ha-expiry").get_by_role("button", name="↻ New code").click()
        fresh = _screen_code(api, base_url)
        assert fresh != previous
        expect(page.locator("[data-ha-code]")).to_have_text(fresh)
        return fresh

    fresh = new_code(code)
    # Still inside the old code's "Copied" time, so only the code change hides it.
    assert page.evaluate("Date.now() < state.haCopied.until")
    expect(tip).not_to_have_class(re.compile(r"\bshow\b"))
    expect(tip).to_have_text("")

    # A copy still in progress when the code changes (the clipboard answers
    # late) doesn't show "Copied" beside the newer code.
    page.evaluate("""() => {
      window.__finishCopy = null;
      // As on HTTPS, where the Clipboard API answers asynchronously.
      Object.defineProperty(window, "isSecureContext", { configurable: true, get: () => true });
      Object.defineProperty(navigator, "clipboard", { configurable: true, value: {
        writeText: () => new Promise(resolve => { window.__finishCopy = resolve; }) } });
    }""")
    page.locator("[data-ha-code]").click()
    page.wait_for_function("typeof window.__finishCopy === 'function'")
    new_code(fresh)
    page.evaluate("window.__finishCopy()")
    page.evaluate("new Promise(resolve => queueMicrotask(resolve))")
    expect(tip).not_to_have_class(re.compile(r"\bshow\b"))
    expect(tip).to_have_text("")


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
        rows = dashboard_page.locator(".ha-clients [data-ha-client]")
        expect(rows).to_have_count(2, timeout=10000)
        row = rows.filter(has_text=CLIENT)
        expect(row.locator("[data-ha-last-used]")).to_have_text("Never used")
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
        paired = row.locator("[data-ha-paired]")
        expect(paired).to_have_text(f"Paired {day}")
        assert paired.get_attribute("title") in expected
    finally:
        api.delete(f"{base_url}/api/test/ha-token", timeout=10)


def test_paired_date_from_an_earlier_year_shows_the_year(controller_zone, base_url: str, api):
    """A client paired in an earlier year reads "Paired Jan 15, 2025", so it
    can't be mistaken for one paired this year; this year's stays "Paired Jan 15"."""
    for name in ("Old Hub", "New Hub"):
        issued = api.post(f"{base_url}/api/test/ha-token",
                          params={"name": name, "scope": "read"}, timeout=10)
        if issued.status_code == 404:
            pytest.skip("Device firmware does not expose test instrumentation")
        issued.raise_for_status()
    try:
        tokyo = dt.timezone(dt.timedelta(hours=9))
        year = dt.datetime.now(tokyo).year
        # The firmware sets created_at when a client pairs, so the earlier
        # year is put on the status the page reads.
        old = int(dt.datetime(year - 1, 1, 15, 12, tzinfo=tokyo).timestamp())

        def backdate(route):
            response = route.fetch()
            body = response.json()
            for client in body.get("clients", []):
                if client["name"] == "Old Hub":
                    client["created_at"] = old
            route.fulfill(response=response, json=body)

        page = controller_zone("JST-9")
        page.route("**/api/ha/status", backdate)
        open_settings(page, "Integrations")
        new = api.get(f"{base_url}/api/ha/status", timeout=10).json()["clients"]
        new_at = dt.datetime.fromtimestamp(
            next(c["created_at"] for c in new if c["name"] == "New Hub"), tokyo)

        def paired(name):
            row = page.locator("[data-ha-client]", has=page.locator("strong", has_text=name))
            return row.locator("[data-ha-paired]")

        expect(paired("Old Hub")).to_have_text(f"Paired Jan 15, {year - 1}", timeout=10000)
        expect(paired("New Hub")).to_have_text(f"Paired {new_at:%b} {new_at.day}")
    finally:
        api.delete(f"{base_url}/api/test/ha-token", timeout=10)


# The longest name a client may have (AUTH_INTEGRATION_NAME_MAX, 32 bytes),
# and one with no spaces, which can only break mid-word.
NARROW_CLIENTS = [
    ("Home Assistant Mechanical Room 1", "control"),
    ("EnergyMonitorUpstairsHallway0123", "read"),
    ("Logger", "read"),
    ("Hub", "control"),
]


def _assert_no_horizontal_overflow(page: Page):
    """Nothing scrolls sideways and nothing in the card sticks out of it. On
    failure the message names what is too wide: the element in the card that
    needs the most width (its min-content width), and the innermost elements
    past the right edge of the screen."""
    overflow = page.evaluate("""() => {
      const doc = document.documentElement;
      const list = document.querySelector('.ha-clients');
      const card = document.querySelector('.settings-layout section.card');
      const box = card.getBoundingClientRect();
      const name = el => `${el.tagName.toLowerCase()}${el.className && typeof el.className === 'string'
          ? '.' + el.className.trim().split(/\\s+/).join('.') : ''} "${(el.textContent || '').trim().slice(0, 24)}"`;
      const result = {
        page: [doc.scrollWidth, doc.clientWidth],
        list: list ? [list.scrollWidth, list.clientWidth] : null,
        outside: [...card.querySelectorAll('*')]
          .filter(el => el.checkVisibility())
          .filter(el => { const r = el.getBoundingClientRect();
                          return r.width && (r.left < box.left - 0.5 || r.right > box.right + 0.5); })
          .map(el => el.outerHTML.slice(0, 80)),
      };
      if (doc.scrollWidth > doc.clientWidth) {
        // The card's widest unbreakable content, measured at min-content width.
        let widest = null;
        for (const el of card.querySelectorAll('*')) {
          if (!el.checkVisibility() || el.closest('svg')) continue;
          const saved = el.style.width;
          el.style.width = 'min-content';
          const w = el.getBoundingClientRect().width;
          el.style.width = saved;
          if (!widest || w > widest.width + 0.5) widest = { element: name(el), width: Math.round(w) };
        }
        result.widest_in_card = widest;
        // Innermost elements anywhere on the page that reach past the screen.
        const past = [...document.body.querySelectorAll('*')]
          .filter(el => el.checkVisibility() && !el.closest('svg')
                  && el.getBoundingClientRect().right > doc.clientWidth + 0.5)
          .filter((el, _, all) => !all.some(o => o !== el && el.contains(o)));
        result.past_edge = past.slice(0, 6).map(el => {
          const r = el.getBoundingClientRect();
          return `${name(el)} ${Math.round(r.width)} px wide, right ${Math.round(r.right)}`;
        });
      }
      return result;
    }""")
    assert overflow["page"][0] <= overflow["page"][1], (
        f"page is {overflow['page'][0]} px wide on a {overflow['page'][1]} px screen; "
        f"widest in card: {overflow.get('widest_in_card')}; past the edge: {overflow.get('past_edge')}")
    if overflow["list"] is not None:
        assert overflow["list"][0] <= overflow["list"][1], overflow
    assert overflow["outside"] == [], overflow


def _client_row(page: Page, name: str):
    return page.locator(".ha-clients [data-ha-client]").filter(
        has=page.get_by_text(name, exact=True))


def test_integrations_fit_a_phone(dashboard_page: Page, base_url: str, api):
    """At 360 px the paired clients stack (name + access, then the dates)
    instead of a five-column table, so nothing scrolls sideways (#421)."""
    tokens = {}
    for name, scope in NARROW_CLIENTS:
        issued = api.post(f"{base_url}/api/test/ha-token",
                          params={"name": name, "scope": scope}, timeout=10)
        if issued.status_code == 404:
            pytest.skip("Device firmware does not expose test instrumentation")
        issued.raise_for_status()
        tokens[name] = issued.json()["token"]
    # One client calls the Home Assistant server, so it has a relative
    # "Last used" time.
    ha_url = os.environ.get("ARCTIC_HA_URL", f"https://{urlsplit(base_url).hostname}:8443")
    used = NARROW_CLIENTS[0][0]
    requests.get(f"{ha_url}/api/v1/capabilities", verify=False, timeout=10,
                 headers={"Authorization": f"Bearer {tokens[used]}"}).raise_for_status()
    try:
        page = dashboard_page
        # A controllable clock, so the "Last used" time can be moved on.
        page.clock.install()
        page.reload(wait_until="domcontentloaded")
        page.wait_for_selector(".hp-status:not(.loading)", timeout=15000)
        page.set_viewport_size({"width": 360, "height": 740})
        # On a phone the settings list drills into one section.
        page.locator('button[aria-label="Settings"]').click()
        page.locator('.settings-nav [data-settings="home_assistant"]').click()
        expect(page.locator(".settings-nav")).to_be_hidden()
        page.locator(".settings-layout .spinner").wait_for(state="detached", timeout=30000)
        rows = page.locator(".ha-clients [data-ha-client]")
        expect(rows).to_have_count(len(NARROW_CLIENTS), timeout=10000)
        _assert_no_horizontal_overflow(page)

        for name, scope in NARROW_CLIENTS:
            row = _client_row(page, name)
            expect(row).to_have_count(1)
            expect(row.locator("[data-ha-scope]")).to_have_text(
                "Read-only" if scope == "read" else "Control")
            expect(row.locator("[data-ha-paired]")).to_have_text(
                re.compile(r"^Paired [A-Z][a-z]{2} \d{1,2}$"))
        # The list re-renders when the status refreshes, so the buttons and
        # the page width are measured together in one snapshot of the DOM,
        # once every row's button has laid out.
        snapshot = page.wait_for_function("""(count) => {
          const doc = document.documentElement;
          const buttons = [...document.querySelectorAll(
              '.ha-clients [data-action="ha-revoke-client"]')]
            .filter(b => b.checkVisibility())
            .map(b => { const r = b.getBoundingClientRect();
                        return {name: b.dataset.clientName, width: r.width, height: r.height}; });
          if (buttons.length !== count || buttons.some(b => !b.width)) return null;
          return {buttons, page: [doc.scrollWidth, doc.clientWidth]};
        }""", arg=len(NARROW_CLIENTS), timeout=10000).json_value()
        assert snapshot["page"][0] <= snapshot["page"][1], snapshot
        assert {b["name"] for b in snapshot["buttons"]} == {n for n, _ in NARROW_CLIENTS}, snapshot
        for b in snapshot["buttons"]:
            assert b["width"] >= 44 and b["height"] >= 44, snapshot
        last_used = _client_row(page, used).locator("[data-ha-last-used]")
        expect(last_used).to_have_text(re.compile(r"^Last used \d+ s ago$"))
        expect(last_used).to_have_attribute("title", re.compile(r"\d:\d\d"))
        # Time moves on: the same row reads in minutes, still "Last used".
        page.clock.fast_forward("02:00")
        expect(last_used).to_have_text(re.compile(r"^Last used [23] min ago$"))
        expect(_client_row(page, "Logger").locator("[data-ha-last-used]")).to_have_text("Never used")

        # Removing from a stacked row still works.
        _client_row(page, "Hub").get_by_role("button", name="Remove Hub", exact=True).click()
        dialog = _confirm_dialog(page)
        with page.expect_response("**/api/ha/revoke"):
            dialog.get_by_role("button", name="Remove", exact=True).click()
        expect(rows).to_have_count(len(NARROW_CLIENTS) - 1)
        names = {c["name"] for c in api.get(f"{base_url}/api/ha/status", timeout=10).json()["clients"]}
        assert names == {name for name, _ in NARROW_CLIENTS} - {"Hub"}
        _assert_no_horizontal_overflow(page)

        # The pairing code fits too.
        with page.expect_response(
                lambda r: r.url.endswith("/api/ha/pair") and r.request.method == "POST"):
            page.get_by_role("button", name="Pair a new integration").click()
        expect(page.locator("[data-ha-code]")).to_have_text(re.compile(r"^\d{6}$"))
        _assert_no_horizontal_overflow(page)
    finally:
        api.delete(f"{base_url}/api/test/ha-token", timeout=10)

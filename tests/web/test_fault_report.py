"""History > Faults: the per-fault report (#454).

The capture list and download are stubbed from a real 3.17.1 capture (HP2,
retargeted to a P06 at a chosen time), so these run on any controller,
including one still on the legacy partition table. Everything else (30-second
history, events, catalog, preferences) is the device's own. One test injects a
real P06 in demo mode and builds its report from the device's data alone.
"""

import json
import os
import re
import time
from pathlib import Path

import pytest
import requests
import urllib3
from playwright.sync_api import Page, expect

urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)

FIXTURES = Path(__file__).resolve().parents[1] / "fault_report_fixtures"
CAP_ID = 900
LIST_RE = re.compile(r"/api/heatpump/fault-captures(\?.*)?$")
DOWNLOAD_RE = re.compile(rf"/api/heatpump/fault-captures/{CAP_ID}$")
HELP = "https://arcticheatpumps.freshdesk.com/support/solutions/articles/60000832840"


def _capture(trip: int, code: str = "P06", cut: bool = False):
    """(list page, download body) for one capture whose trigger is `code` at `trip`."""
    raw = (FIXTURES / "hp2_freeze_capture.json").read_text().replace('"freeze_protection"', f'"{code}"')
    cap = json.loads(raw)
    shift = trip - cap["header"]["trip_unix"]
    cap["id"] = CAP_ID
    h = cap["header"]
    h["trip_unix"] = trip
    for g in h.get("groups", []) + h.get("episodes", []):
        g["first_unix"] += shift
        if "last_unix" in g:
            g["last_unix"] += shift
        if g.get("ledger"):
            g["ledger"]["last_unix"] += shift
    for f in cap["frames"]:
        if "unix" in f:
            f["unix"] += shift
    page = json.loads((FIXTURES / "hp2_freeze_list.json").read_text().replace('"freeze_protection"', f'"{code}"'))
    entry = page["captures"][0]
    entry.update(id=CAP_ID, trip_unix=trip, groups=h["groups"])
    page.update(captures=[entry], total=1, offset=0)
    body = json.dumps(cap, separators=(",", ":"))   # compact, as the controller sends it
    if cut:
        # The stream stopped part-way through the frames.
        body = body[: int(len(body) * 0.6)]
    return page, body


def _errors(history, active=()):
    return {"demo_mode": True, "connected": True, "has_errors": bool(active), "error_count": len(active),
            "active": list(active), "history": list(history)}


def _fault(code, occurred, cleared=None, name="Low pressure", active=False):
    return {"code": code, "name": name, "description": name, "severity": "error", "active": active,
            "occurred": occurred, "cleared": cleared, "help_url": HELP}


def _json(route, data, status=200, headers=None):
    route.fulfill(status=status, content_type="application/json", headers=headers or {},
                  body=data if isinstance(data, str) else json.dumps(data))


def _events(trip, code="P06"):
    """The trip's own events, newest first, as /api/events pages them."""
    fault = {"fault_code": code, "fault_label": "Refrigerant pressure too low", "payload": 17024}
    evs = [
        {"type": "compressor_on", "category": "operation", "timestamp": trip - 240, "payload": 0},
        {"type": "error_appeared", "category": "problems", "timestamp": trip, **fault},
        {"type": "compressor_off", "category": "operation", "timestamp": trip + 1, "payload": 0},
        {"type": "error_cleared", "category": "problems", "timestamp": trip + 120, **fault},
    ]
    return sorted(evs, key=lambda e: -e["timestamp"])


def _events_route(route, evs):
    q = dict(p.split("=", 1) for p in route.request.url.split("?", 1)[1].split("&") if "=" in p)
    off, lim = int(q.get("offset", 0)), int(q.get("limit", 50))
    page = evs[off:off + lim]
    _json(route, {"total": len(evs), "offset": off, "count": len(page), "events": page})


class Stub:
    """Routes the errors and fault-capture endpoints for one page."""

    def __init__(self, page: Page, history, active=(), capture_trip=None, cut=False, open_=False):
        self.page = page
        self.errors = _errors(history, active)
        self.list, self.body = (_capture(capture_trip, cut=cut) if capture_trip else
                                ({"available": True, "captures": [], "total": 0, "offset": 0, "config": {}}, None))
        if open_ and self.list["captures"]:
            self.list["captures"][0].update(open=True, complete=False, close_reason=None)
        self.download = None          # override: callable(route) -> None
        self.downloads = 0
        self.events = _events(capture_trip or history[0]["occurred"]) if history else []
        page.route("**/api/heatpump/errors", lambda r: _json(r, self.errors))
        page.route(LIST_RE, lambda r: _json(r, self.list))
        page.route(DOWNLOAD_RE, self._download)
        page.route("**/api/events?*", lambda r: _events_route(r, self.events))

    def _download(self, route):
        self.downloads += 1
        if self.download:
            self.download(route)
        else:
            _json(route, self.body)

    def open_faults(self):
        self.page.evaluate("location.hash = '#/faults'")
        self.page.reload()
        expect(self.page.locator(".hist-seg-btn", has_text="Faults")).to_have_attribute("aria-selected", "true")


def _row(page: Page, code: str):
    return page.locator(f'.fault-row[data-fault="{code}"]')


def _open_report(page: Page, row):
    with page.expect_popup() as info:
        row.locator('[data-action="fault-report"]').click()
    report = info.value
    report.wait_for_url(re.compile(r"^blob:"), timeout=60000)
    expect(report.locator("h1")).to_contain_text("Fault report", timeout=30000)
    return report


@pytest.fixture
def trip():
    """A fault two hours ago, inside any history retention."""
    return int(time.time()) - 2 * 3600


class TestFaultRows:
    def test_labels_say_what_data_each_fault_has(self, dashboard_page: Page, trip):
        old = int(time.time()) - 60 * 86400
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120), _fault("E19", trip - 600, trip - 540, "Old"),
                                     _fault("E50", old, old + 60, "Very old")], capture_trip=trip)
        stub.open_faults()
        p06, e19, e50 = _row(dashboard_page, "P06"), _row(dashboard_page, "E19"), _row(dashboard_page, "E50")
        expect(p06.locator(".rep-btn")).to_have_text("Fault report")
        expect(p06.locator(".rep-note")).to_have_text("Second-by-second data")
        expect(p06.locator(".raw-link")).to_have_text("Raw capture (JSON)")
        expect(e19.locator(".rep-note")).to_have_text("30-second history only")
        expect(e19.locator(".raw-link")).to_have_count(0)
        # Older than the controller's own history: no report, no chart link.
        expect(e50).to_contain_text("No report: history from then is no longer kept")
        expect(e50.locator(".rep-btn")).to_have_count(0)
        expect(e50.locator('[data-action="fault-view"]')).to_have_count(0)
        expect(p06.locator('[data-action="fault-view"]')).to_have_count(1)

    def test_open_capture_says_when_the_report_is_ready(self, dashboard_page: Page):
        now = int(time.time())
        stub = Stub(dashboard_page, [], active=[_fault("P06", now - 60, active=True)], capture_trip=now - 60, open_=True)
        stub.open_faults()
        note = dashboard_page.locator('.fault-active[data-fault="P06"] .rep-ready')
        expect(note).to_contain_text("Fault report ready at about")
        expect(note).to_contain_text("once the 5 minutes after the fault are recorded")

    def test_one_report_at_a_time_with_step_progress(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120), _fault("E19", trip - 600, trip - 540, "Old")],
                    capture_trip=trip)
        held = []
        stub.download = held.append
        stub.open_faults()
        with dashboard_page.expect_request(DOWNLOAD_RE):
            with dashboard_page.expect_popup() as info:
                _row(dashboard_page, "P06").locator(".rep-btn").click()
        busy = _row(dashboard_page, "P06").locator(".rep-busy")
        expect(busy).to_contain_text("Generating report")
        expect(busy).to_contain_text("reading second-by-second data")
        other = _row(dashboard_page, "E19").locator(".rep-btn")
        expect(other).to_be_disabled()
        expect(other).to_have_attribute("title", "Wait for the other report to finish")
        assert held, "the download is being held"
        _json(held[0], stub.body)
        report = info.value
        report.wait_for_url(re.compile(r"^blob:"), timeout=60000)
        expect(other).to_be_enabled()
        expect(busy).to_have_count(0)

    def test_busy_controller_counts_down_and_retries(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.download = lambda r: (_json(r, {"error": "busy"}, 503, {"Retry-After": "2"}) if stub.downloads == 1
                                   else _json(r, stub.body))
        stub.open_faults()
        with dashboard_page.expect_popup() as info:
            _row(dashboard_page, "P06").locator(".rep-btn").click()
        expect(_row(dashboard_page, "P06").locator(".f-msg.warn")).to_contain_text("Controller busy. Trying again in")
        report = info.value
        report.wait_for_url(re.compile(r"^blob:"), timeout=60000)
        expect(report.locator("#fine")).to_be_visible()
        assert stub.downloads == 2

    def test_retries_are_bounded_and_the_error_stays_in_the_row(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.download = lambda r: _json(r, {"error": "busy"}, 503, {"Retry-After": "1"})
        stub.open_faults()
        with dashboard_page.expect_popup() as info:
            _row(dashboard_page, "P06").locator(".rep-btn").click()
        msg = _row(dashboard_page, "P06").locator(".f-msg.bad")
        expect(msg).to_have_text(re.compile(r"Couldn't generate the report: the controller is busy\. Try again in a minute\."),
                                 timeout=30000)
        assert stub.downloads == 4, "one try and three retries"
        assert info.value.is_closed(), "the placeholder tab is closed on failure"
        # Try again, then Dismiss clears the message.
        stub.download = None
        with dashboard_page.expect_popup() as again:
            msg.get_by_role("button", name="Try again").click()
        again.value.wait_for_url(re.compile(r"^blob:"), timeout=60000)
        expect(msg).to_have_count(0)

    def test_dismiss_clears_an_error(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.download = lambda r: _json(r, {"error": "boom"}, 500)
        stub.open_faults()
        with dashboard_page.expect_popup():
            _row(dashboard_page, "P06").locator(".rep-btn").click()
        msg = _row(dashboard_page, "P06").locator(".f-msg.bad")
        expect(msg).to_contain_text("Couldn't generate the report: something went wrong on the controller.")
        msg.get_by_role("button", name="Dismiss").click()
        expect(_row(dashboard_page, "P06").locator(".f-msg.bad")).to_have_count(0)
        expect(_row(dashboard_page, "P06").locator(".rep-btn")).to_be_enabled()

    def test_cut_download_still_makes_a_report_with_a_warning(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip, cut=True)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator(".cov.warn")).to_be_visible()
        expect(report.locator("#fine")).to_be_visible()
        expect(_row(dashboard_page, "P06").locator(".f-msg.warn")).to_contain_text(
            "part of the second-by-second data is missing")

    def test_raw_capture_downloads_and_its_error_stays_inline(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.download = lambda r: _json(r, {"error": "boom"}, 500)
        stub.open_faults()
        row = _row(dashboard_page, "P06")
        row.locator(".raw-link").click()
        msg = row.locator(".f-msg.bad")
        expect(msg).to_contain_text("Couldn't download the raw capture")
        stub.download = None
        with dashboard_page.expect_download() as dl:
            msg.get_by_role("button", name="Try again").click()
        assert re.fullmatch(rf"[\w.-]+-fault-capture-{CAP_ID}\.json", dl.value.suggested_filename)
        assert json.loads(Path(dl.value.path()).read_text())["id"] == CAP_ID

    def test_phone_width(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        dashboard_page.set_viewport_size({"width": 390, "height": 844})
        stub.open_faults()
        row = _row(dashboard_page, "P06")
        expect(row.locator(".rep-btn")).to_be_visible()
        expect(row.locator(".rep-note")).to_be_visible()
        expect(row.locator(".raw-link")).to_be_hidden()
        assert dashboard_page.evaluate("document.documentElement.scrollWidth") <= 390


def test_touch_targets_are_44px(dashboard_page, browser, base_url, trip):
    # A touch device needs its own context; it reuses dashboard_page's session.
    context = browser.new_context(viewport={"width": 390, "height": 844}, has_touch=True, is_mobile=True,
                                  storage_state=dashboard_page.context.storage_state(),
                                  ignore_https_errors=True)
    page = context.new_page()
    try:
        Stub(page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        page.goto(f"{base_url}/#/faults", wait_until="domcontentloaded")
        btn = _row(page, "P06").locator(".rep-btn")
        expect(btn).to_be_visible(timeout=20000)
        assert btn.bounding_box()["height"] >= 44
    finally:
        context.close()


def test_signing_in_on_the_faults_page_reads_the_captures(browser, base_url, trip):
    # Signing in straight onto #/faults must read the capture list and retention
    # without a reload: the rows used to say "30-second history only" for a
    # captured fault and offer reports for faults older than the history.
    from conftest import _browser_login
    old = int(time.time()) - 60 * 86400
    context = browser.new_context(viewport={"width": 1280, "height": 900}, ignore_https_errors=True)
    page = context.new_page()
    try:
        Stub(page, [_fault("P06", trip, trip + 120), _fault("E50", old, old + 60, "Very old")], capture_trip=trip)
        page.goto(f"{base_url}/#/faults", wait_until="domcontentloaded")
        page.wait_for_selector(".rail, .login-card", timeout=20000)
        _browser_login(page)
        expect(_row(page, "P06").locator(".rep-note")).to_have_text("Second-by-second data", timeout=20000)
        expect(_row(page, "E50")).to_contain_text("No report: history from then is no longer kept")
    finally:
        context.close()


def test_blocked_popup_downloads_the_report_and_names_the_file(dashboard_page: Page, trip):
    stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
    stub.open_faults()
    dashboard_page.evaluate("window.open = () => null")
    with dashboard_page.expect_download() as info:
        _row(dashboard_page, "P06").locator(".rep-btn").click()
    name = info.value.suggested_filename
    assert name.endswith(".html") and "P06" in name
    toast = dashboard_page.locator(".toast", has_text="Fault report downloaded")
    expect(toast.locator(".toast-detail")).to_have_text(name)


class TestReport:
    def test_report_contents_and_isolation(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator("h1")).to_contain_text("P06")
        expect(report.locator(".demo")).to_have_text("Demo data")
        expect(report.locator(".verdict")).to_contain_text("What happened")
        expect(report.locator(".tiles .tile")).to_have_count(4)
        expect(report.locator("#fine svg").first).to_be_visible()
        expect(report.locator("#lead svg").first).to_be_visible()
        expect(report.locator("table.ev")).to_be_visible()
        expect(report.locator("h2", has_text="Registers that changed")).to_be_visible()
        assert report.title().startswith("Fault report: (P06)")
        # No network: the CSP blocks requests, and the page made none.
        blocked = report.evaluate("() => fetch('/api/status').then(() => 'sent', () => 'blocked')")
        assert blocked == "blocked"
        assert report.evaluate("performance.getEntriesByType('resource').length") == 0
        # Nothing reaches back to the dashboard.
        assert report.evaluate("window.opener") is None

    def test_fault_text_cannot_inject_markup(self, dashboard_page: Page, trip):
        evil = '</script><img src=x onerror="window.__pwned=1"><!--'
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120, name=evil)], capture_trip=trip)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator("h1")).to_contain_text(evil)
        assert report.evaluate("window.__pwned") is None
        assert report.locator('img[src="x"]').count() == 0

    def test_no_capture_falls_back_to_30_second_history(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)])
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator(".cov.warn").first).to_contain_text("No second-by-second data for this trip.")
        expect(report.locator("#fine")).to_have_count(0)
        expect(report.locator("h2", has_text="Around the trip")).to_contain_text("30 min before to 10 min after")
        expect(report.locator("h2", has_text="Registers that changed")).to_have_count(0)
        assert stub.downloads == 0

    def test_save_gives_a_working_offline_file(self, dashboard_page: Page, trip, tmp_path):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        with report.expect_download() as dl:
            report.locator("button.save").click()
        name = dl.value.suggested_filename
        assert re.fullmatch(r"[\w.-]+-fault-P06-\d{8}-\d{6}\.html", name), name
        saved = tmp_path / name
        dl.value.save_as(saved)
        html = saved.read_text()
        assert "Content-Security-Policy" in html and 'nonce=""' not in html
        offline = dashboard_page.context.new_page()
        try:
            offline.goto(saved.as_uri())
            expect(offline.locator("h1")).to_contain_text("P06")
            expect(offline.locator("#fine svg").first).to_be_visible()
        finally:
            offline.close()

    def test_unit_toggle_defaults_to_the_preference_and_persists(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        dashboard_page.route("**/api/preferences", lambda r: _json(r, {**r.fetch().json(), "temp_unit": "fahrenheit"}))
        stub.open_faults()
        dashboard_page.evaluate("localStorage.removeItem('reportUnit')")
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator('.units button[data-u="F"]')).to_have_attribute("aria-pressed", "true")
        expect(report.locator(".tiles")).to_contain_text("°F")
        report.locator('.units button[data-u="C"]').click()
        expect(report.locator(".tiles")).to_contain_text("°C")
        report.close()
        again = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(again.locator('.units button[data-u="C"]')).to_have_attribute("aria-pressed", "true")
        dashboard_page.evaluate("localStorage.removeItem('reportUnit')")

    @pytest.mark.parametrize("fmt", ["A4", "Letter"])
    def test_print_layout(self, dashboard_page: Page, trip, fmt):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator("#fine svg").first).to_be_visible()
        box = report.locator("#fine").bounding_box()
        report.mouse.move(box["x"] + box["width"] / 2, box["y"] + 60)
        expect(report.locator("#fine .tschart-card")).to_be_visible()
        # Real Ctrl+P fires beforeprint; page.pdf() doesn't, so fire it here.
        report.evaluate("dispatchEvent(new Event('beforeprint'))")
        report.emulate_media(media="print")
        expect(report.locator("button.save")).to_be_hidden()
        expect(report.locator("#fine .tschart-card")).to_be_hidden()
        assert report.evaluate("getComputedStyle(document.getElementById('p2')).breakBefore") == "page"
        # Drawn at the paper's width (190 mm), not the screen's.
        assert report.evaluate("document.querySelector('#fine svg').getBoundingClientRect().width") <= 720
        # The 1 Hz chart and its note fit on page 1 under the tiles (printable height in CSS px).
        printable = {"A4": 1024, "Letter": 958}[fmt]
        bottom = report.evaluate("(() => { const r = document.getElementById('fine').nextElementSibling"
                                 ".getBoundingClientRect(); return r.bottom + scrollY; })()")
        assert bottom < printable - 10, bottom
        # Short print panes keep sane axis labels.
        labels = report.locator("#fine svg text").all_text_contents()
        assert labels and max(len(t) for t in labels) <= 8, labels
        # Sort headers keep their labels on pages where the header repeats.
        expect(report.locator("table.regs th .print-only").first).to_be_visible()
        pdf = report.pdf(format=fmt, print_background=True)
        pages = len(re.findall(rb"/Type\s*/Page[^s]", pdf))
        assert 2 <= pages <= 6, pages
        report.emulate_media(media="screen")
        report.evaluate("dispatchEvent(new Event('afterprint'))")
        assert report.evaluate("document.querySelector('#fine svg').getBoundingClientRect().width") > 720


def test_real_injected_p06_gets_a_report(dashboard_page: Page, base_url: str):
    """A real P06 in demo mode, built from the device's own data."""
    key = {"X-API-Key": os.environ["ARCTIC_API_KEY"]} if os.environ.get("ARCTIC_API_KEY") else {}

    def demo(body):
        r = requests.patch(f"{base_url}/api/heatpump/demo", json=body, headers=key, timeout=10, verify=False)
        assert r.status_code == 200, r.text

    dashboard_page.evaluate("location.hash = '#/faults'")
    dashboard_page.reload()
    try:
        demo({"fault:P06": 1})
        expect(dashboard_page.locator('.fault-active[data-fault="P06"]')).to_be_visible(timeout=20000)
    finally:
        demo({"clear_faults": True})
    expect(dashboard_page.locator(".fault-active")).to_have_count(0, timeout=20000)
    row = _row(dashboard_page, "P06").first
    expect(row.locator(".rep-btn")).to_be_visible(timeout=20000)
    expect(row.locator(".rep-note")).to_have_text(re.compile(r"Second-by-second data|30-second history only"))
    report = _open_report(dashboard_page, row)
    expect(report.locator("h1")).to_contain_text("P06")
    expect(report.locator(".demo")).to_have_text("Demo data")
    expect(report.locator("#lead svg").first).to_be_visible()
    expect(report.locator("table.ev")).to_contain_text("P06")

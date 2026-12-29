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


def _capture(trip: int, code: str = "P06", cut: float | bool = False):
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
        body = body[: int(len(body) * (0.6 if cut is True else cut))]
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
        self.events_override = None   # override: callable(route) -> None
        self.events = _events(capture_trip or history[0]["occurred"]) if history else []
        page.route("**/api/heatpump/errors", lambda r: _json(r, self.errors))
        page.route(LIST_RE, lambda r: _json(r, self.list))
        page.route(DOWNLOAD_RE, self._download)
        page.route("**/api/events?*", lambda r: (self.events_override or (lambda r: _events_route(r, self.events)))(r))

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
        expect(p06.locator(".raw-link")).to_have_text("Raw data (JSON)")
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
        note = dashboard_page.locator('.fault-active[data-fault="P06"] .rep-note')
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
        # While waiting, the countdown replaces the progress line (no spinner, no step).
        busy = _row(dashboard_page, "P06").locator(".rep-busy")
        expect(busy).to_contain_text("Controller busy. Trying again in")
        expect(busy.locator(".spinner-inline")).to_have_count(0)
        expect(_row(dashboard_page, "P06").locator(".f-msg.warn")).to_have_count(0)
        report = info.value
        report.wait_for_url(re.compile(r"^blob:"), timeout=60000)
        expect(report.locator("#fine")).to_be_visible()
        assert stub.downloads == 2

    def test_busy_capture_is_retried_three_times_then_falls_back(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.download = lambda r: _json(r, {"error": "busy"}, 503, {"Retry-After": "1"})
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator("#fine")).to_have_count(0)
        expect(_row(dashboard_page, "P06").locator(".f-msg.warn")).to_have_text(re.compile(
            r"Report opened with 30-second history only: the controller was busy\."))
        assert stub.downloads == 4, "one try and three retries"

    def test_retries_are_bounded_and_the_error_stays_in_the_row(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        calls = []

        def busy(route):
            calls.append(route.request.url)
            _json(route, {"error": "busy"}, 503, {"Retry-After": "1"})
        stub.events_override = busy
        stub.open_faults()
        with dashboard_page.expect_popup() as info:
            _row(dashboard_page, "P06").locator(".rep-btn").click()
        msg = _row(dashboard_page, "P06").locator(".f-msg.bad")
        expect(msg).to_have_text(re.compile(r"Couldn't generate the report: the controller is busy\. Try again in a minute\."),
                                 timeout=30000)
        assert len(calls) == 4, "one try and three retries"
        assert info.value.is_closed(), "the placeholder tab is closed on failure"
        # Try again, then Dismiss clears the message.
        stub.events_override = None
        with dashboard_page.expect_popup() as again:
            msg.get_by_role("button", name="Try again").click()
        again.value.wait_for_url(re.compile(r"^blob:"), timeout=60000)
        expect(msg).to_have_count(0)

    def test_dismiss_clears_an_error(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.events_override = lambda r: _json(r, {"error": "boom"}, 500)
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
        expect(msg).to_contain_text("Couldn't download the raw data")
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

    def test_unavailable_capture_store_is_final_and_says_why(self, dashboard_page: Page, trip):
        """A 503 without Retry-After is not retried: the report uses the history."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.download = lambda r: _json(r, {"available": False, "reason": "partition_table"}, 503)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator(".cov.warn").first).to_contain_text("No second-by-second data for this trip.")
        expect(_row(dashboard_page, "P06").locator(".f-msg.warn")).to_have_text(re.compile(
            r"Report opened with 30-second history only: second-by-second data isn't available on this controller\."))
        assert stub.downloads == 1

    def test_cut_before_the_trip_falls_back_with_a_warning(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip, cut=0.15)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator("#fine")).to_have_count(0)
        expect(_row(dashboard_page, "P06").locator(".f-msg.warn")).to_contain_text(
            "Report opened with 30-second history only: the second-by-second download didn't finish.")
        # A cut download may work next time: the row still offers the capture.
        expect(_row(dashboard_page, "P06").locator(".rep-note")).to_have_text("Second-by-second data")

    def test_steady_trickle_is_cut_at_the_download_limit(self, dashboard_page: Page, trip):
        """A download that keeps sending a byte at a time ends at the overall limit."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        dashboard_page.evaluate("""([body, id]) => {
          window.__frTest = { download: 3000 };
          const real = window.fetch;
          window.fetch = (url, opt) => {
            if (!String(url).endsWith('/fault-captures/' + id)) return real(url, opt);
            const enc = new TextEncoder();
            const stream = new ReadableStream({ start(c) {
              c.enqueue(enc.encode(body.slice(0, Math.floor(body.length * 0.7))));
              const t = setInterval(() => c.enqueue(enc.encode(' ')), 100);
              opt.signal.addEventListener('abort', () => { clearInterval(t); c.error(new DOMException('aborted', 'AbortError')); });
            } });
            return Promise.resolve(new Response(stream, { status: 200, headers: { 'content-type': 'application/json' } }));
          };
        }""", [stub.body, CAP_ID])
        start = time.monotonic()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        assert time.monotonic() - start < 30
        expect(report.locator("#fine")).to_be_visible()
        warn = _row(dashboard_page, "P06").locator(".f-msg.warn")
        expect(warn).to_have_text(re.compile(r"Report opened, but part of the second-by-second data is missing\."))
        expect(warn).not_to_contain_text("busy")

    def test_unresolved_competing_candidate_falls_back(self, dashboard_page: Page, trip):
        """A second file that may hold the trip but can't be read: no guessing."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        other = json.loads(json.dumps(stub.list["captures"][0]))
        other.update(id=CAP_ID + 1, trip_unix=trip - 200, code="E49")
        other["groups"] = [{"code": "E49", "episode_id": 3, "first_unix": trip - 200, "role": "onset", "legacy": False,
                            "captured": [1], "ledger": None},
                           {"code": "P06", "episode_id": 4, "first_unix": trip - 100, "role": "onset", "legacy": False,
                            "captured": [1], "ledger": None}]
        stub.list["captures"].append(other)
        stub.list["total"] = 2
        dashboard_page.route(re.compile(rf"/api/heatpump/fault-captures/{CAP_ID + 1}$"),
                             lambda r: _json(r, {"error": "busy"}, 503, {"Retry-After": "1"}))
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator("#fine")).to_have_count(0)
        expect(_row(dashboard_page, "P06").locator(".f-msg.warn")).to_contain_text(
            "Report opened with 30-second history only: the controller was busy.")

    def test_replaced_capture_drops_the_label_and_raw_link(self, dashboard_page: Page, trip):
        """Rolling replacement: once the capture is gone from the list, the row
        stops claiming second-by-second data."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        row = _row(dashboard_page, "P06")
        _open_report(dashboard_page, row).close()
        expect(row.locator(".rep-note")).to_have_text("Second-by-second data")
        newer = json.loads(json.dumps(stub.list["captures"][0]))
        newer.update(id=CAP_ID + 5, trip_unix=trip + 3000, code="E49", groups=[])
        stub.list["captures"] = [newer]
        dashboard_page.evaluate("frLoadList(true).then(() => render())")
        expect(row.locator(".rep-note")).to_have_text("30-second history only")
        expect(row.locator(".raw-link")).to_have_count(0)

    def test_candidate_still_listed_after_a_404_is_not_skipped(self, dashboard_page: Page, trip):
        """A 404 is retried after re-reading the list; a file still listed that
        404s again is unresolved, so the report falls back instead of trusting
        whichever other file answered."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.download = lambda r: _json(r, {"error": "not found"}, 404)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator("#fine")).to_have_count(0)
        expect(_row(dashboard_page, "P06").locator(".f-msg.warn")).to_contain_text(
            "Report opened with 30-second history only: the recording couldn't be found on the controller.")
        assert stub.downloads == 2
        # Nothing was checked: the row neither claims the data nor rules it out.
        report.close()
        expect(_row(dashboard_page, "P06").locator(".rep-note")).to_have_text("May include second-by-second data")
        expect(_row(dashboard_page, "P06").locator(".raw-link")).to_have_count(0)

    def test_raw_bytes_are_kept_only_for_an_unchanged_closed_file(self, dashboard_page: Page, trip):
        """The bytes a report read are reused for Raw data only while the file
        is closed and unchanged. The prefix of an open file is never kept, and
        a file that grows or closes under the same id is downloaded again."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        entry = stub.list["captures"][0]
        got = dashboard_page.evaluate("""([c, body]) => {
          const open = Object.assign({}, c, {open: true, complete: false}), cap = JSON.parse(body);
          FR.raw = {}; FR.list = {available: true, captures: [open], total: 1};
          frKeepRaw(open, cap, 'open prefix');
          const fromOpenEntry = c.id in FR.raw;
          frKeepRaw(c, Object.assign({}, cap, {header: Object.assign({}, cap.header, {open: true})}), 'open prefix');
          const fromOpenHeader = c.id in FR.raw;
          // Read while open, then the file closed: the old bytes don't count.
          FR.raw[c.id] = {fp: FaultModel.captureFp(open), text: 'open prefix'};
          FR.list = {available: true, captures: [c], total: 1};
          const afterClose = frCachedRaw(c.id);
          frPrune();
          return [fromOpenEntry, fromOpenHeader, afterClose, c.id in FR.raw];
        }""", [entry, stub.body])
        assert got == [False, False, None, False], got
        # End to end: a report reads the closed file; the file then grows
        # under the same id; Raw data downloads it again.
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        report.close()
        n = stub.downloads
        with dashboard_page.expect_download():
            _row(dashboard_page, "P06").locator(".raw-link").click()
        assert stub.downloads == n, "an unchanged closed file is reused"
        entry["frames"] += 30
        entry["bytes"] = entry.get("bytes", 0) + 4096
        dashboard_page.evaluate("frLoadList(true).then(() => render())")
        with dashboard_page.expect_download():
            _row(dashboard_page, "P06").locator(".raw-link").click()
        assert stub.downloads == n + 1, "a changed file is downloaded again"

    def test_legacy_summary_report_shows_its_configured_window(self, dashboard_page: Page, trip):
        """A summary capture shows what it holds and, separately, the window it
        was configured to keep, even when the transfer was clean."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        cap = json.loads(stub.body)
        cap["header"].update(kind="summary", post_s=240)
        cap["frames"] = [f for f in cap["frames"] if f.get("t_ms", 0) <= 90_000]
        cap["end"]["frames"] = sum(1 for f in cap["frames"] if "regs" in f)
        stub.body = json.dumps(cap, separators=(",", ":"))
        stub.list["captures"][0].update(kind="summary", post_s=240, frames=cap["end"]["frames"])
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        cov = report.locator(".cov")
        text = " ".join(cov.inner_text().split())
        assert re.search(r"before and 1\W+min\W+\d+\W+s after the trip", text), text
        expect(cov).to_contain_text("Repeated trip: a shorter recording was kept, 4 min after a trip")

    def test_capture_changing_under_the_same_id_drops_the_cached_label(self, dashboard_page: Page, trip):
        """A file that held no trace of the fault is remembered as coarse only
        while it is unchanged: once it gains frames (a later marker, say) under
        the same id, the row goes back to "may include"."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)])
        stub.list, stub.body = _capture(trip - 200, code="E49")
        entry = stub.list["captures"][0]
        entry["groups"] = entry["groups"] + [{"code": "P06", "episode_id": 4, "first_unix": trip - 100, "role": "onset",
                                               "legacy": False, "captured": [1], "ledger": None}]
        stub.open_faults()
        row = _row(dashboard_page, "P06")
        expect(row.locator(".rep-note")).to_have_text("May include second-by-second data")
        report = _open_report(dashboard_page, row)
        expect(report.locator("#fine")).to_have_count(0)
        report.close()
        expect(row.locator(".rep-note")).to_have_text("30-second history only")
        # Same id, more frames: the cached answer no longer stands.
        entry["frames"] += 30
        entry["bytes"] = entry.get("bytes", 0) + 4096
        dashboard_page.evaluate("frLoadList(true).then(() => render())")
        expect(row.locator(".rep-note")).to_have_text("May include second-by-second data")

    def test_deadline_while_the_api_queue_is_saturated(self, dashboard_page: Page, trip):
        """A report that times out while its requests wait in the shared queue
        never sends them once the queue frees up."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        sent = []
        dashboard_page.wait_for_function("FR.list && !FR.listLoading && queue.length === 0")
        expect(_row(dashboard_page, "P06").locator(".rep-btn")).to_be_enabled()
        dashboard_page.on("request", lambda r: sent.append(r.url))
        # Fill all three request slots, as three hung requests would.
        dashboard_page.evaluate("window.__frTest = { report: 2000 }; activeRequests += 3")
        with dashboard_page.expect_popup():
            _row(dashboard_page, "P06").locator(".rep-btn").click()
        expect(_row(dashboard_page, "P06").locator(".f-msg.bad")).to_contain_text(
            "Couldn't generate the report: the controller took too long.", timeout=20000)
        assert dashboard_page.evaluate("queue.length") > 0, "the report's request never queued"
        dashboard_page.evaluate("activeRequests -= 3; runQueue()")
        dashboard_page.wait_for_function("queue.length === 0")
        assert not [u for u in sent if "/api/events" in u], "an expired report's queued request was sent"

    def test_deadline_during_list_pagination_publishes_nothing(self, dashboard_page: Page, trip):
        """The capture list is read within the report's deadline; if that
        passes part-way, no further page is read and the half list isn't used."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        base = stub.list["captures"][0]
        dummies = [dict(base, id=2000 + i, code="E49", trip_unix=trip + 3000 + i, groups=[]) for i in range(200)]
        held, offsets = [], []
        # The page's own first read of the list has finished; from here on
        # every list request is the report's.
        dashboard_page.wait_for_function("FR.list && !FR.listLoading")

        def pages(route):
            off = int(re.search(r"offset=(\d+)", route.request.url).group(1)) if "offset=" in route.request.url else 0
            offsets.append(off)
            page = {**stub.list, "captures": dummies[off:off + 64], "total": 200, "offset": off}
            if off == 64:
                held.append((route, page))
            else:
                _json(route, page)
        dashboard_page.route(LIST_RE, pages)
        # No timed re-read of the list during the test.
        dashboard_page.evaluate("window.__frTest = { report: 2000, poll: 1e9 }")
        with dashboard_page.expect_popup():
            _row(dashboard_page, "P06").locator(".rep-btn").click()
        expect(_row(dashboard_page, "P06").locator(".f-msg.bad")).to_contain_text(
            "Couldn't generate the report: the controller took too long.", timeout=20000)
        assert held, "page 2 was requested"
        for route, page in held:
            _json(route, page)
        dashboard_page.wait_for_function("queue.length === 0 && activeRequests === 0")
        assert offsets == [0, 64], offsets
        assert dashboard_page.evaluate("FR.list.total") != 200

    def test_raw_data_rejects_an_incomplete_body(self, dashboard_page: Page, trip):
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.download = lambda r: r.fulfill(status=200, content_type="application/json", body=stub.body[:5000])
        stub.open_faults()
        row = _row(dashboard_page, "P06")
        row.locator(".raw-link").click()
        expect(row.locator(".f-msg.bad")).to_have_text(re.compile(r"Couldn't download the raw data: the download didn't finish\."))
        cap = json.loads(stub.body)
        cap["end"] = {"frames": 10, "truncated": True, "reason": "preempted"}
        stub.download = lambda r: _json(r, cap)
        row.locator(".f-msg.bad").get_by_role("button", name="Try again").click()
        expect(row.locator(".f-msg.bad")).to_have_text(re.compile(r"Couldn't download the raw data: the controller is busy\."))


class TestFaultWhilePageOpen:
    """A fault that starts, closes its capture or clears while the Faults page
    is showing is noticed without a reload (the list re-polls)."""

    def _stub(self, page):
        stub = Stub(page, [])
        page.add_init_script("window.__frTest = { poll: 2000 }")
        return stub

    def _set(self, stub, trip, *, active, open_):
        page, body = _capture(trip)
        if open_:
            page["captures"][0].update(open=True, complete=False, close_reason=None)
        stub.list, stub.body = page, body
        f = _fault("P06", trip, None if active else trip + 90, active=active)
        stub.errors = _errors([] if active else [f], [f] if active else [])
        stub.events = _events(trip)

    def test_active_fault_card_gets_the_report_when_the_capture_closes(self, dashboard_page: Page):
        stub = self._stub(dashboard_page)
        stub.open_faults()
        trip = int(time.time()) - 400       # the 5 minutes after it are already past
        self._set(stub, trip, active=True, open_=True)
        card = dashboard_page.locator('.fault-active[data-fault="P06"]')
        expect(card.locator(".rep-note")).to_contain_text("Fault report not ready yet", timeout=30000)
        self._set(stub, trip, active=True, open_=False)
        expect(card.locator(".rep-btn")).to_be_visible(timeout=30000)
        expect(card.locator(".rep-note")).to_have_text("Second-by-second data")
        report = _open_report(dashboard_page, card)
        expect(report.locator("#fine")).to_be_visible()

    def test_fault_that_clears_early_gets_its_report_in_the_row(self, dashboard_page: Page):
        stub = self._stub(dashboard_page)
        stub.open_faults()
        trip = int(time.time()) - 60
        self._set(stub, trip, active=True, open_=True)
        card = dashboard_page.locator('.fault-active[data-fault="P06"]')
        expect(card.locator(".rep-note")).to_contain_text("Fault report ready at about", timeout=30000)
        self._set(stub, trip, active=False, open_=True)
        row = _row(dashboard_page, "P06")
        expect(row.locator(".rep-note")).to_contain_text("Fault report ready at about", timeout=30000)
        self._set(stub, trip, active=False, open_=False)
        expect(row.locator(".rep-btn")).to_be_visible(timeout=30000)
        expect(row.locator(".rep-note")).to_have_text("Second-by-second data")

    def test_active_fault_without_a_capture_offers_a_report(self, dashboard_page: Page):
        stub = self._stub(dashboard_page)
        stub.open_faults()
        trip = int(time.time()) - 120
        self._set(stub, trip, active=True, open_=False)
        stub.list = {"available": True, "captures": [], "total": 0, "offset": 0, "config": {}}
        card = dashboard_page.locator('.fault-active[data-fault="P06"]')
        expect(card.locator(".rep-note")).to_have_text("30-second history only", timeout=30000)
        report = _open_report(dashboard_page, card)
        expect(report.locator(".cov.warn").first).to_contain_text("No second-by-second data for this trip.")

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
        assert report.evaluate("performance.getEntriesByType('resource').length") == 0
        # Nothing reaches back to the dashboard.
        assert report.evaluate("window.opener") is None

    def test_report_page_cannot_reach_the_controller(self, dashboard_page: Page, trip):
        """Every way out (fetch, WebSocket, beacon, form post, image) at the
        controller's absolute URL is blocked by the CSP and sends nothing."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        sent = []
        report.on("request", lambda r: sent.append(r.url))
        origin = dashboard_page.evaluate("location.origin")
        got = report.evaluate("""async (o) => {
          window.__v = [];
          document.addEventListener('securitypolicyviolation', e => window.__v.push(e.effectiveDirective));
          const f = await fetch(o + '/api/status').then(() => 'sent', () => 'blocked');
          try { new WebSocket(o.replace(/^http/, 'ws') + '/ws'); } catch (e) { /* blocked */ }
          try { navigator.sendBeacon(o + '/api/status', 'x'); } catch (e) { /* blocked */ }
          const img = new Image(); img.src = o + '/favicon.ico';
          const form = document.createElement('form'); form.method = 'post'; form.action = o + '/api/test/reset';
          document.body.append(form); try { form.submit(); } catch (e) { /* blocked */ }
          return f;
        }""", origin)
        assert got == "blocked"
        report.wait_for_function("window.__v.includes('connect-src') && window.__v.includes('img-src') && window.__v.includes('form-action')")
        assert [u for u in sent if not u.startswith(("blob:", "data:"))] == []

    def test_fault_text_cannot_inject_markup(self, dashboard_page: Page, trip):
        """Text from the fault, the events and the register catalog all go in as text."""
        evil = '</script><img src=x onerror="window.__pwned=1"><!--'
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120, name=evil)], capture_trip=trip)
        for e in stub.events:
            if "fault_label" in e:
                e["fault_label"] = evil

        def catalog(route):
            c = route.fetch().json()
            for r in c.get("registers", []):
                r["name"] = evil
            _json(route, c)
        dashboard_page.route("**/api/heatpump/catalog", catalog)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        expect(report.locator("h1")).to_contain_text(evil)
        expect(report.locator("table.regs")).to_contain_text(evil)
        expect(report.locator("table.ev tbody")).to_contain_text(evil)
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

    def test_phone_report_axis_keeps_both_ends(self, dashboard_page: Page, trip):
        """At 390 px the 1 Hz chart's time axis still shows both ends of the
        ±5 min window and the trip, all inside the chart."""
        stub = Stub(dashboard_page, [_fault("P06", trip, trip + 120)], capture_trip=trip)
        stub.open_faults()
        report = _open_report(dashboard_page, _row(dashboard_page, "P06"))
        report.set_viewport_size({"width": 390, "height": 844})
        report.wait_for_function("document.querySelector('#fine svg').getBoundingClientRect().width < 390")
        # The chart redraws on the next animation frame after a resize.
        report.evaluate("new Promise(r => requestAnimationFrame(() => requestAnimationFrame(r)))")
        labels = report.evaluate("""(() => { const svg = document.querySelector('#fine svg'), b = svg.getBoundingClientRect();
          return [...svg.querySelectorAll('text.tschart-time')].map(t => { const r = t.getBoundingClientRect();
            return [t.textContent, r.left >= b.left - 0.5 && r.right <= b.right + 0.5]; }); })()""")
        texts = [t for t, _ in labels]
        for want in ("\u22125 min", "trip", "+5 min"):
            assert want in texts, labels
        assert all(inside for _, inside in labels), labels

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
        requests_made = []
        offline.on("request", lambda r: requests_made.append(r.url))
        try:
            offline.goto(saved.as_uri())
            expect(offline.locator("h1")).to_contain_text("P06")
            expect(offline.locator("#fine svg").first).to_be_visible()
            offline.mouse.move(400, 900)
            # The saved file loads itself and nothing else.
            assert requests_made == [saved.as_uri()], requests_made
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
        # Drawn at the paper's width (190 mm), not the screen's.
        assert report.evaluate("document.querySelector('#fine svg').getBoundingClientRect().width") <= 720
        # The 1 Hz chart section is kept whole (break-inside: avoid) and no
        # page break is forced anywhere: it fits on page 1 under the tiles or
        # flows whole onto the next page.
        printable = {"A4": 1024, "Letter": 958}[fmt]
        styles = report.evaluate("""(() => { const w = document.getElementById('fine').parentNode,
            p2 = document.getElementById('p2'), s = getComputedStyle(w);
          return { inside: s.breakInside, before: s.breakBefore, p2: getComputedStyle(p2).breakBefore,
                   h: w.getBoundingClientRect().height }; })()""")
        assert styles["inside"] == "avoid", styles
        assert styles["before"] != "page" and styles["p2"] != "page", styles
        assert styles["h"] < printable - 10, styles
        # Tall enough to read (UX7), and still sane axis labels.
        assert report.evaluate("document.getElementById('fine').getBoundingClientRect().height") >= 420
        labels = report.locator("#fine svg text").all_text_contents()
        assert labels and max(len(t) for t in labels) <= 8, labels
        # Sort headers keep their labels on pages where the header repeats.
        expect(report.locator("table.regs th .print-only").first).to_be_visible()
        # The register table stays inside the 190 mm text width.
        widths = report.evaluate("(() => { const p = document.querySelector('.page').getBoundingClientRect(),"
                                 " t = document.querySelector('table.regs').getBoundingClientRect();"
                                 " return [t.right, p.right]; })()")
        assert widths[0] <= widths[1] + 1, widths
        pdf = report.pdf(format=fmt, print_background=True)
        pages = len(re.findall(rb"/Type\s*/Page[^s]", pdf))
        assert 2 <= pages <= 6, pages
        report.emulate_media(media="screen")
        report.evaluate("dispatchEvent(new Event('afterprint'))")
        assert report.evaluate("document.querySelector('#fine svg').getBoundingClientRect().width") > 720


def test_real_injected_p06_gets_a_report(dashboard_page: Page, base_url: str):
    """A real P06 in demo mode, built from the device's own data. On a unit
    that can capture (the CI bench) the capture windows are shrunk so the
    trip's file closes in seconds and the report must use it; on the legacy
    partition table the row says 30-second history only."""
    key = {"X-API-Key": os.environ["ARCTIC_API_KEY"]} if os.environ.get("ARCTIC_API_KEY") else {}

    def call(method, path, body=None, timeout=10):
        r = requests.request(method, f"{base_url}{path}", json=body, headers=key, timeout=timeout, verify=False)
        assert r.status_code == 200, f"{method} {path}: {r.status_code} {r.text[:200]}"
        return r.json() if r.content else None

    capture = call("GET", "/api/info")["fault_capture"]["available"]
    try:
        if capture:
            # End any episode left by an earlier test, then use short windows.
            call("POST", "/api/test/fault-capture-config",
                 {"settle": True, "close_grace_ms": 0, "pre_s": 5, "post_s": 8, "keyframe_s": 4, "quiet_s": 1},
                 timeout=40)
        dashboard_page.evaluate("location.hash = '#/faults'")
        dashboard_page.reload()
        try:
            call("PATCH", "/api/heatpump/demo", {"fault:P06": 1})
            expect(dashboard_page.locator('.fault-active[data-fault="P06"]')).to_be_visible(timeout=20000)
            if capture:
                # The row notices the capture closing by itself (re-poll).
                dashboard_page.evaluate("window.__frTest = { poll: 2000 }")
                card = dashboard_page.locator('.fault-active[data-fault="P06"]')
                expect(card.locator(".rep-note")).to_have_text("Second-by-second data", timeout=45000)
        finally:
            call("PATCH", "/api/heatpump/demo", {"clear_faults": True})
        expect(dashboard_page.locator(".fault-active")).to_have_count(0, timeout=20000)
        row = _row(dashboard_page, "P06").first
        expect(row.locator(".rep-btn")).to_be_visible(timeout=20000)
        expect(row.locator(".rep-note")).to_have_text(
            "Second-by-second data" if capture else "30-second history only", timeout=30000)
        report = _open_report(dashboard_page, row)
        expect(report.locator("h1")).to_contain_text("P06")
        expect(report.locator(".demo")).to_have_text("Demo data")
        expect(report.locator("#lead svg").first).to_be_visible()
        expect(report.locator("table.ev")).to_contain_text("P06")
        if capture:
            expect(report.locator("#fine svg").first).to_be_visible()
            expect(report.locator("table.regs tbody tr").first).to_be_visible()
            expect(_row(dashboard_page, "P06").first.locator(".f-msg.warn")).to_have_count(0)
        else:
            expect(report.locator(".cov.warn").first).to_contain_text("No second-by-second data")
    finally:
        # Whatever failed above, the shortened windows must not outlive the test.
        if capture:
            call("POST", "/api/test/fault-capture-config", {"reset": True})
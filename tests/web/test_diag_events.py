"""Diagnostic raw-write / bus-pause events get their own titles on the dashboard.

They are stored as ``param_changed`` with a reserved AP byte (so v3.16.0 keeps
them) and the API adds a ``diag`` field. The page must show "Diagnostic write",
"Communication paused" and "Communication resumed", with the result in words, never the reserved "AP164" / "AP240" / "AP241".
The device's answer is faked with page.route, so this runs on any bench.
"""

import json
import time

import pytest
from playwright.sync_api import Page, expect


@pytest.fixture(autouse=True)
def _drop_routes_on_teardown(page: Page):
    """Unroute before the page closes so no handler outlives the test."""
    yield
    page.unroute_all(behavior="ignoreErrors")


def _event(ts, **fields):
    e = {"type": "param_changed", "category": "changes", "timestamp": ts, "boot_id": 1,
         "uptime_ms": 1000, "payload": 0}
    e.update(fields)
    return e


def test_diag_events_are_labelled(dashboard_page: Page):
    page = dashboard_page
    ts = int(time.time()) - 60
    events = [
        _event(ts, diag="bus_resumed", param="AP241", seconds=20),
        _event(ts - 1, diag="register_written", param="AP164", addr=36, **{"from": 129},
               to=1, result="ack", acked=True),
        _event(ts - 2, diag="bus_paused", param="AP240", seconds=20),
    ]
    body = {"total": 3, "offset": 0, "count": 3, "current_boot_id": 1, "events": events}
    page.route("**/api/events?*", lambda route: route.fulfill(
        status=200, content_type="application/json", body=json.dumps(body)))
    page.locator(".rail .nav-link", has_text="History").click()
    page.locator(".hist-seg-btn", has_text="Events").click()

    titles = page.locator("#event-list .event-title")
    details = page.locator("#event-list .event-detail")
    expect(titles).to_have_text(["Communication resumed", "Diagnostic write", "Communication paused"])
    expect(details).to_have_text(["After 20 s", "Register 36: 129 → 1, accepted", "For 20 s"])
    expect(page.locator("#event-list")).not_to_contain_text("AP164")
    expect(page.locator("#event-list")).not_to_contain_text("Advanced parameter changed")

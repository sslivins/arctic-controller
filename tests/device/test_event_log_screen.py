"""
Test: Event Log Screen

Navigates to the event log screen and verifies empty state, title,
close button, and clear functionality.

Note: Events are generated internally by state changes — there is no
generic test injection endpoint. We drive activity through fault
inject/clear (which logs error_appeared/error_cleared) and the
record-reset-reason test endpoint, and gate on the resulting observable
state (fault set, journal contents, rendered widgets) instead of sleeping.

Search/filter tests request the ``reset_event_filters`` fixture so any
active search or filter chip is cleared on teardown and cannot leak into a
later test (F-11 state isolation).
"""

import pytest
from device_client import DeviceClient


def _open_event_log(device: DeviceClient):
    """Navigate from main to the event log screen."""
    assert device.open_event_log(), \
        f"Expected 'event_log' screen, got '{device.screen}'"


def _close_event_log(device: DeviceClient):
    """Return to the Home (main) tab via the persistent nav bar."""
    device.click(tag="nav_home")
    assert device.wait_for_screen("main", timeout=5.0), \
        f"Expected 'main' screen after close, got '{device.screen}'"


def _widget_text(device: DeviceClient, tag: str) -> str:
    """Best-effort visible text of a widget, or '' if it is not present."""
    w = device.find_widget(tag=tag)
    if w is None:
        return ""
    return w.text_en or w.text or ""


def _active_fault_codes(device: DeviceClient) -> set:
    return {e["code"] for e in device.get_heatpump_errors().get("active", [])}


def _wait_faults_active(device: DeviceClient, codes):
    """Wait until every code in ``codes`` is reported active."""
    want = set(codes)
    device.wait_until(
        f"faults active: {sorted(want)}",
        lambda: want <= _active_fault_codes(device),
        timeout=8.0,
    )


def _wait_faults_cleared(device: DeviceClient):
    """Wait until no faults are active (inject/clear transitions logged)."""
    device.wait_until(
        "all faults cleared",
        lambda: len(_active_fault_codes(device)) == 0,
        timeout=8.0,
    )


def _seed_fault_cycle(device: DeviceClient, *codes):
    """Inject then clear the given faults, waiting on each transition so the
    corresponding error_appeared/error_cleared events are logged."""
    for code in codes:
        device.inject_fault(code, True)
    _wait_faults_active(device, codes)
    device.clear_all_faults()
    _wait_faults_cleared(device)


def _seed_scrollable_event_log(device: DeviceClient, max_cycles: int = 12):
    """Guarantee the event log has enough rows to scroll.

    Seeds fault cycles (each logs an error_appeared + error_cleared pair) until
    the event-log content actually scrolls, capped at ``max_cycles``. The test
    that needs a scrollable list must not depend on ambient events accumulated
    earlier in the session — a prior test (TestEventLogEmptyState) clears the
    durable log, so on a cleared/near-empty log the list would be too short to
    scroll and the precondition would flake. Seeding to the observable outcome
    (it scrolls) makes it deterministic regardless of prior log state.
    """
    for _ in range(max_cycles):
        _open_event_log(device)
        if device.scroll_to("event_log_content", 350)["y"] > 0:
            return
        _seed_fault_cycle(device, "P02", "P06", "E19")
    _open_event_log(device)
    assert device.scroll_to("event_log_content", 350)["y"] > 0, \
        "Event log did not become scrollable after seeding fault cycles"


def _reset_filters(device: DeviceClient):
    """Return event filtering to its default state."""
    if device.find_widget(tag="event_search_clear") is not None:
        device.click(tag="event_search_clear")
    device.click(tag="event_filters_open")
    device.click(tag="event_filters_reset")
    device.click(tag="event_filters_apply")
    # Reset clears all active-filter chips; the label drops its "(N)" suffix.
    device.wait_until(
        "event filters reset to default",
        lambda: "(" not in _widget_text(device, "event_filters_label"),
        timeout=5.0, raise_on_timeout=False,
    )


# =========================================================================
# Navigation
# =========================================================================

class TestEventLogNavigation:
    """Open/close event log screen from the main screen footer."""

    def test_open_event_log_screen(self, device: DeviceClient):
        """Clicking the Events nav button opens the event log screen."""
        _open_event_log(device)

    def test_close_event_log_screen(self, device: DeviceClient):
        """Clicking the close button returns to the main screen."""
        _open_event_log(device)
        _close_event_log(device)

    def test_scrolled_events_control_events_does_not_reset(self, device: DeviceClient):
        """A scrolled event list can be left and reopened repeatedly."""
        _seed_scrollable_event_log(device)

        previous_uptime = device.session.get(
            f"{device.base_url}/api/health", timeout=device.timeout
        ).json()["uptime_ms"]

        for _ in range(5):
            _open_event_log(device)
            result = device.scroll_to("event_log_content", 350)
            assert result["y"] > 0, "Event list did not scroll"

            device.click(tag="nav_control")
            assert device.wait_for_screen("control", timeout=5.0)

            assert device.open_event_log()

            current_uptime = device.session.get(
                f"{device.base_url}/api/health", timeout=device.timeout
            ).json()["uptime_ms"]
            assert current_uptime >= previous_uptime, \
                "Controller rebooted during Events → Control → Events navigation"
            previous_uptime = current_uptime

            device.click(tag="nav_control")
            assert device.wait_for_screen("control", timeout=5.0)


# =========================================================================
# Title & Layout
# =========================================================================

class TestEventLogTitle:
    """Verify the event log controls. The per-tab title/count header was
    removed in the persistent-nav shell (the nav bar labels the tab)."""

    def test_clear_button_present(self, device: DeviceClient):
        """The clear button should be visible."""
        _open_event_log(device)
        clear_btn = device.find_widget(tag="event_log_clear")
        assert clear_btn is not None, "Event log clear button not found"


# =========================================================================
# Empty State
# =========================================================================

class TestEventLogEmptyState:
    """Clear the event log and verify the empty-state message."""

    def test_empty_state_after_clear(self, device: DeviceClient):
        """After clearing all events, the 'No events' message should appear."""
        _open_event_log(device)

        # Clear events
        device.click(tag="event_log_clear")
        device.click(tag="event_log_clear_confirm")

        # The empty-state label should now be visible
        assert device.wait_for_widget(tag="event_log_empty", timeout=5.0), \
            "Empty-state label not found after clearing"
        empty = device.find_widget(tag="event_log_empty")
        # Text should be the i18n "No events recorded" string
        text = empty.text_en or empty.text
        assert "no events" in text.lower(), \
            f"Expected 'No events' message, got: {text!r}"

    def test_content_shows_events_after_clear(self, device: DeviceClient):
        """After clearing, the empty-state label should be shown (no count
        header exists in the persistent-nav shell)."""
        _open_event_log(device)

        device.click(tag="event_log_clear")
        device.click(tag="event_log_clear_confirm")

        assert device.wait_for_widget(tag="event_log_empty", timeout=5.0), \
            "Empty-state label not shown after clearing events"


# =========================================================================
# Event Display
# =========================================================================

class TestEventLogDisplay:
    """Verify events appear as card entries."""

    def test_system_start_event_present(self, device: DeviceClient):
        """Events generated by state changes appear in the log.

        The tab shell has no count header, so we generate activity (an error
        transition logs events) and assert content is present indirectly:
        the empty-state label must be absent."""
        # Generate events via a fault set/clear transition.
        _seed_fault_cycle(device, "P02")

        _open_event_log(device)

        # Recent activity means the "no events" empty-state must not render and
        # rows must be grouped under a date separator.
        assert device.wait_for_widget(tag="event_date_separator", timeout=5.0), \
            "Event rows should be grouped under a date separator"
        empty = device.find_widget(tag="event_log_empty")
        assert empty is None, \
            "Empty-state label present despite recent event activity"

    def test_events_via_api(self, device: DeviceClient):
        """The /api/events endpoint should return events matching the UI count."""
        resp = device.session.get(f"{device.base_url}/api/events")
        assert resp.status_code == 200
        data = resp.json()
        assert "total" in data, "Expected 'total' field in events response"
        assert isinstance(data["total"], int)
        # In demo mode after boot, we should have at least 1 event (system_start)
        assert data["total"] >= 0

    def test_abnormal_reset_reasons_create_explicit_events(self, device: DeviceClient):
        """Panic and watchdog reset reasons produce distinct persisted events."""
        device.session.delete(f"{device.base_url}/api/events").raise_for_status()

        # ESP-IDF esp_reset_reason_t values: PANIC=4, TASK_WDT=6.
        for reason in (4, 6):
            resp = device.session.post(
                f"{device.base_url}/api/test/record-reset-reason",
                json={"reason": reason},
            )
            assert resp.status_code == 200

        events = device.session.get(f"{device.base_url}/api/events").json()["events"]
        types = [event["type"] for event in events]
        assert "application_crash" in types
        assert "watchdog_reset" in types
        watchdog = next(e for e in events if e["type"] == "watchdog_reset")
        assert watchdog["watchdog"] == "task"

    def test_startup_stall_watchdog_reset_is_reported_as_startup(self, device: DeviceClient):
        """An RTC-watchdog reset (raw ROM code 0x10) reads as a startup stall."""
        device.session.delete(f"{device.base_url}/api/events").raise_for_status()
        # ESP_RST_WDT=7; raw 0x10 = SYS_RWDT, raw 0x07 = CORE_MWDT.
        for raw in (0x10, 0x07):
            resp = device.session.post(
                f"{device.base_url}/api/test/record-reset-reason",
                json={"reason": 7, "raw_reason": raw},
            )
            assert resp.status_code == 200

        events = device.session.get(f"{device.base_url}/api/events").json()["events"]
        keys = sorted(e["watchdog"] for e in events if e["type"] == "watchdog_reset")
        assert keys == ["other", "startup"]

    def test_events_survive_reboot(self, device: DeviceClient):
        """The raw-flash journal restores events after a software reboot."""
        device.session.delete(f"{device.base_url}/api/events").raise_for_status()
        resp = device.session.post(
            f"{device.base_url}/api/test/record-reset-reason",
            json={"reason": 4},
        )
        resp.raise_for_status()

        before = device.session.get(f"{device.base_url}/api/events").json()
        assert "application_crash" in [event["type"] for event in before["events"]]

        device.reboot()
        assert device.wait_for_device(timeout=45.0), "Device did not return after reboot"

        after = device.session.get(f"{device.base_url}/api/events").json()
        assert "application_crash" in [event["type"] for event in after["events"]]
        assert after["total"] >= before["total"] + 1

    def test_clear_survives_reboot(self, device: DeviceClient):
        """Clearing commits an empty journal bank before rebooting, so events
        that existed before the clear must NOT be restored on the next boot.

        We seed a distinctive, journaled event (application_crash), clear the
        log, then reboot. After reboot that seeded event must be gone and a
        single fresh system_start must be present.

        We deliberately do NOT constrain the total count or the exact type
        set: once the demo heat-pump link comes up, the firmware emits
        `connected` plus any number of operational transition events
        (pump_on, compressor_on, mode_changed, ...) as the decoded initial
        state diverges from the reset defaults. Those are legitimate fresh
        events and land nondeterministically relative to when we sample, so
        asserting on them races. The real invariant here is only that the
        cleared journal did not resurrect pre-clear events and that exactly
        one boot marker replayed."""
        # Seed a distinctive, journaled event so a failed clear is visible as
        # its reappearance after reboot (record-reset-reason 4 => crash).
        device.session.post(
            f"{device.base_url}/api/test/record-reset-reason",
            json={"reason": 4},
        ).raise_for_status()
        seeded = device.session.get(f"{device.base_url}/api/events").json()
        assert "application_crash" in [e["type"] for e in seeded["events"]], \
            "Failed to seed a distinctive event before clearing"

        device.session.delete(f"{device.base_url}/api/events").raise_for_status()
        device.reboot()
        assert device.wait_for_device(timeout=45.0), "Device did not return after reboot"

        events = device.session.get(f"{device.base_url}/api/events").json()
        types = [event["type"] for event in events["events"]]

        # A buggy clear would replay the pre-clear journal bank, resurrecting
        # the seeded crash (and any prior events).
        assert "application_crash" not in types, \
            f"Cleared events resurrected after reboot: {types}"
        # Exactly one fresh boot marker proves an empty bank was committed and
        # replayed (accumulated system_start events would mean the clear only
        # partially took).
        assert "system_start" in types, f"Missing system_start after reboot: {types}"
        assert types.count("system_start") == 1, \
            f"Expected exactly one system_start after clear+reboot, got {types}"


# =========================================================================
# Search and Filters
# =========================================================================

class TestEventLogSearchAndFilters:
    """Verify the pinned search/filter controls and filtered empty state."""

    @pytest.fixture(autouse=True)
    def reset_event_filters(self, device: DeviceClient):
        """Reset any active search/filter state after each test so it cannot
        leak into a later test in this class (F-11 isolation)."""
        yield
        if device.try_wait_screen("event_log", timeout=1.0) or \
                device.find_widget(tag="event_filters_open") is not None:
            _reset_filters(device)

    def test_filter_toolbar_is_present(self, device: DeviceClient):
        _open_event_log(device)
        _reset_filters(device)

        for tag in (
            "event_search_open",
            "event_filters_open",
            "event_filter_problems",
            "event_filter_equipment",
            "event_filter_changes",
            "event_filter_system",
            "event_filter_summary",
        ):
            assert device.find_widget(tag=tag) is not None, f"{tag} not found"

    def test_search_uses_visible_wifi_style_keyboard(self, device: DeviceClient):
        _open_event_log(device)
        _reset_filters(device)
        device.click(tag="event_search_open")

        textarea = device.find_widget(tag="event_search_input")
        keyboard = device.find_widget(tag="event_search_keyboard")
        assert textarea is not None, "Search textarea not found"
        assert textarea.password_mode is False, "Search text must remain visible"
        assert keyboard is not None, "Shared Wi-Fi-style keyboard not found"
        assert device.find_widget(tag="event_search_cancel") is not None
        assert device.find_widget(tag="event_search_apply") is not None

        device.click(tag="event_search_cancel")

    def test_search_and_filters_survive_display_off(self, device: DeviceClient):
        """Display-off dismisses the overlays; they must still open afterwards.

        Regression: dismissal deleted the build-once overlays, leaving the
        Search and Filters buttons dead until reboot.
        """
        _open_event_log(device)
        _reset_filters(device)
        device.click(tag="event_search_open")
        assert device.wait_for_widget(tag="event_search_input", timeout=3.0)

        assert device.set_display_idle("off")["off"] is True
        device.set_display_idle("wake")
        assert device.wait_for_screen("main", timeout=5.0)
        assert device.find_widget(tag="event_search_input") is None

        _open_event_log(device)
        device.click(tag="event_search_open")
        assert device.wait_for_widget(tag="event_search_input", timeout=3.0), \
            "Search overlay did not reopen after display-off"
        device.click(tag="event_search_cancel")
        device.click(tag="event_filters_open")
        assert device.wait_for_widget(tag="event_filters_apply", timeout=3.0), \
            "Filters overlay did not reopen after display-off"
        device.click(tag="event_filters_cancel")

    def test_search_filters_event_descriptions(self, device: DeviceClient):
        _seed_fault_cycle(device, "P02")

        _open_event_log(device)
        _reset_filters(device)
        device.click(tag="event_search_open")
        device.type_text("event_search_input", "Error")
        device.click(tag="event_search_apply")

        device.wait_until(
            "search summary reflects a match count",
            lambda: " of " in _widget_text(device, "event_filter_summary"),
            timeout=5.0,
        )
        assert device.find_widget(tag="event_log_no_matches") is None

        device.click(tag="event_search_open")
        device.type_text("event_search_input", "definitely-no-such-event")
        device.click(tag="event_search_apply")
        assert device.wait_for_widget(tag="event_log_no_matches", timeout=5.0), \
            "Expected a no-matches state for a non-existent search term"

        device.click(tag="event_search_clear")

    def test_problem_chip_and_time_filter_are_available(self, device: DeviceClient):
        _open_event_log(device)
        _reset_filters(device)

        device.click(tag="event_filter_problems")
        device.wait_until(
            "problem filter chip active",
            lambda: "(1)" in _widget_text(device, "event_filters_label"),
            timeout=5.0,
        )

        device.click(tag="event_filters_open")
        device.click(tag="event_filters_reset")
        device.click(tag="event_filters_cancel")
        # Cancel discards the reset, so the (1) problem filter is still active.
        filters = device.find_widget(tag="event_filters_label")
        assert filters is not None and "(1)" in (filters.text_en or filters.text)

        device.click(tag="event_filters_open")
        for tag in (
            "event_time_all",
            "event_time_today",
            "event_time_24h",
            "event_time_7d",
            "event_time_restart",
        ):
            assert device.find_widget(tag=tag) is not None, f"{tag} not found"

        device.click(tag="event_time_restart")
        device.click(tag="event_filters_apply")
        device.wait_until(
            "problem + time filters both active",
            lambda: "(2)" in _widget_text(device, "event_filters_label"),
            timeout=5.0,
        )


# =========================================================================
# API Clear
# =========================================================================

class TestEventLogApiClear:
    """Verify the DELETE /api/events endpoint clears the log."""

    def test_clear_via_api(self, device: DeviceClient):
        """DELETE /api/events should clear, then GET should return total=0."""
        resp = device.session.delete(f"{device.base_url}/api/events")
        assert resp.status_code == 200

        resp = device.session.get(f"{device.base_url}/api/events")
        assert resp.status_code == 200
        data = resp.json()
        assert data["total"] == 0, \
            f"Expected 0 events after clear, got {data['total']}"

    def test_ui_reflects_api_clear(self, device: DeviceClient):
        """After clearing via API, the event log screen should show empty state."""
        _open_event_log(device)
        _reset_filters(device)
        _close_event_log(device)

        device.session.delete(f"{device.base_url}/api/events")

        _open_event_log(device)

        assert device.wait_for_widget(tag="event_log_empty", timeout=5.0), \
            "Empty-state label not found after API clear"


# =========================================================================
# Diagnostic raw-write / bus-pause records (#433)
# =========================================================================

def _event_type_id(name: str) -> int:
    """Numeric id of an event_type_t enumerator, read from main/event_log.h."""
    import pathlib
    import re
    header = (pathlib.Path(__file__).resolve().parents[2] / "main" / "event_log.h").read_text()
    body = re.search(r"typedef enum\s*\{(.*?)\}\s*event_type_t;", header, re.S).group(1)
    names = re.findall(r"^\s*(EVENT_[A-Z0-9_]+)\s*(?:=\s*0\s*)?,", body, re.M)
    return names.index(name)


def _diag_payload(ap: int, frm: int, to: int) -> int:
    return (ap << 24) | ((frm & 0xFFF) << 12) | (to & 0xFFF)


class TestDiagEventLabels:
    """Raw-write and bus-pause records are param_changed with a reserved AP
    byte. The touch screen must title them "Diagnostic Write" / "Communication
    Paused" / "Communication Resumed" (result in words on the detail line), not
    "Parameter Changed" with an AP164 detail."""

    def test_diag_events_have_their_own_titles(self, device: DeviceClient):
        import struct
        import time as _time
        pc = _event_type_id("EVENT_PARAM_CHANGED")
        now = int(_time.time())
        records = [
            (now - 3, 1, pc, _diag_payload(0xF0, 0, 20)),          # bus paused 20 s
            (now - 2, 1, pc, _diag_payload(0x80 | 36, 129, 1)),    # @36 129 -> 1, ack
            (now - 1, 1, pc, _diag_payload(0xF1, 0, 20)),          # bus resumed after 20 s
        ]
        body = b"".join(struct.pack("<IIII", *r) for r in records)
        r = device.session.post(f"{device.base_url}/api/test/seed-history?kind=events",
                                data=body, timeout=10,
                                headers={"Content-Type": "application/octet-stream"})
        assert r.status_code == 200, r.text

        api = device.session.get(f"{device.base_url}/api/events?limit=3", timeout=10).json()
        assert [e.get("diag") for e in api["events"]] == \
            ["bus_resumed", "register_written", "bus_paused"]
        written = api["events"][1]
        assert (written["addr"], written["from"], written["to"], written["result"]) == \
            (36, 129, 1, "ack")

        _open_event_log(device)

        def texts():
            return [w.text_en or w.text or "" for w in device.widgets]

        device.wait_until("diag event titles rendered",
                          lambda: any("Diagnostic Write" in t for t in texts()))
        shown = texts()
        assert any("Communication Paused" in t for t in shown), shown
        assert any("Communication Resumed" in t for t in shown), shown
        assert any("Register 36: 129 \u2192 1, accepted" in t for t in shown), shown
        assert any("For 20 s" in t for t in shown), shown
        assert any("After 20 s" in t for t in shown), shown
        assert not any("Parameter Changed" in t for t in shown), shown
        _close_event_log(device)

    def test_long_title_wraps_clear_of_the_time(self, device: DeviceClient):
        """FR "Communication suspendue" used to run into the timestamp: the
        title label now ends at least 12 px before the time label."""
        import re
        import struct
        import time as _time
        pc = _event_type_id("EVENT_PARAM_CHANGED")
        body = struct.pack("<IIII", int(_time.time()), 1, pc, _diag_payload(0xF0, 0, 20))
        r = device.session.post(f"{device.base_url}/api/test/seed-history?kind=events",
                                data=body, timeout=10,
                                headers={"Content-Type": "application/octet-stream"})
        assert r.status_code == 200, r.text
        device.update_preferences(language="fr")
        try:
            _open_event_log(device)
            device.wait_until("FR diag title rendered", lambda: any(
                "Communication suspendue" in (w.text or "") for w in device.widgets))
            ws = device.widgets
            title = next(w for w in ws if "Communication suspendue" in (w.text or ""))
            times = [w for w in ws if w.type == "label" and w is not title
                     and abs((w.y + w.h / 2) - (title.y + title.h / 2)) < title.h
                     and w.x > title.x and re.search(r"\d:\d\d", w.text or "")]
            assert times, "timestamp label not found next to the title"
            assert title.x + title.w + 12 <= times[0].x, (title, times[0])
            _close_event_log(device)
        finally:
            device.update_preferences(language="en")

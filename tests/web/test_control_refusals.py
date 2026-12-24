"""Control page power card: a refused power write never looks like it worked,
and a unit whose power can't be switched shows power as view-only (#433).

The device's answers are faked with page.route, so these run on any bench:
status says what the card should show, and PUT /api/heatpump/power refuses.
"""

import json
import re

import pytest
from playwright.sync_api import Page, expect

POWER_FAILED_BODY = ("The heat pump didn't accept the command. Use the shut-off switch "
                     "beside the heat pump, or its circuit breaker.")
POWER_UNAVAILABLE_NOTE = ("Turning the heat pump on or off isn't available on this unit. "
                          "Use the shut-off switch beside the heat pump, or its circuit breaker.")


@pytest.fixture(autouse=True)
def _drop_routes_on_teardown(page: Page):
    """Unroute before the page closes: a status poll still inside its
    route.fetch() must not throw into the next test's setup."""
    yield
    page.unroute_all(behavior="ignoreErrors")


def _fake_status(page: Page, **fields):
    """Serve the real status with ``fields`` forced, on every poll."""
    def patch(route):
        resp = route.fetch()
        body = resp.json()
        body.update(fields)
        route.fulfill(response=resp, json=body)
    page.route("**/api/heatpump/status", patch)


def _refuse_power(page: Page, status: int, error: str) -> list:
    """Answer PUT /api/heatpump/power with ``status``; return the requests seen."""
    seen = []

    def refuse(route):
        seen.append(route.request.post_data_json)
        route.fulfill(status=status, content_type="application/json",
                      body=json.dumps({"success": False, "error": error}))
    page.route("**/api/heatpump/power", refuse)
    return seen


def _open_control(page: Page):
    page.locator('.rail .nav-link[data-route="control"]').click()
    expect(page.get_by_role("heading", name="Control", exact=True)).to_be_visible()
    # navigate() re-renders once the parameters load; edit only after that.
    expect(page.locator('form[data-form="ap"]').first).to_be_attached()


def _toasts(page: Page):
    return page.locator("#toasts .toast")


class TestPowerRefused:
    def test_refused_power_on_shows_error_and_keeps_state(self, dashboard_page: Page):
        page = dashboard_page
        _fake_status(page, connected=True, unit_on=False, power_control=True)
        seen = _refuse_power(page, 502, "The heat pump didn't accept the power command.")
        _open_control(page)
        button = page.locator('.power-btn[data-action="power-hold"]')
        expect(button).to_have_text("Power on")

        button.click()
        error = page.locator("#toasts .toast.bad")
        expect(error).to_contain_text("Couldn't turn the heat pump on")
        expect(error).to_contain_text(POWER_FAILED_BODY)
        assert seen == [{"on": True}]
        expect(page.locator("#toasts .toast.good")).to_have_count(0)
        expect(_toasts(page).filter(has_text="Power turned on")).to_have_count(0)
        # State comes from status, which still says off.
        expect(button).to_have_text("Power on")

    def test_refused_hold_off_shows_error_and_keeps_state(self, dashboard_page: Page):
        page = dashboard_page
        _fake_status(page, connected=True, unit_on=True, power_control=True)
        seen = _refuse_power(page, 502, "The heat pump didn't accept the power command.")
        _open_control(page)
        button = page.locator('.power-btn[data-action="power-hold"]')
        expect(button).to_contain_text("Hold for 3 seconds to power off")

        box = button.bounding_box()
        page.mouse.move(box["x"] + box["width"] / 2, box["y"] + box["height"] / 2)
        page.mouse.down()
        error = page.locator("#toasts .toast.bad")
        expect(error).to_contain_text("Couldn't turn the heat pump off", timeout=8000)
        page.mouse.up()
        assert seen == [{"on": False}]
        expect(_toasts(page).filter(has_text="Power turned off")).to_have_count(0)
        expect(page.locator('.power-btn[data-action="power-hold"]')).to_contain_text(
            "Hold for 3 seconds to power off")

    def test_200_with_success_false_is_an_error(self, dashboard_page: Page):
        """Older firmware said "refused" as 200 {success:false}: still an error."""
        page = dashboard_page
        _fake_status(page, connected=True, unit_on=False, power_control=True)
        seen = _refuse_power(page, 200, "")
        _open_control(page)
        button = page.locator('.power-btn[data-action="power-hold"]')
        expect(button).to_have_text("Power on")  # the faked status has landed
        button.click()
        expect(page.locator("#toasts .toast.bad")).to_contain_text("Couldn't turn the heat pump on")
        assert seen == [{"on": True}]
        expect(_toasts(page).filter(has_text="Power turned on")).to_have_count(0)

    def test_409_shows_the_server_reason(self, dashboard_page: Page):
        page = dashboard_page
        reason = "Power control isn't available on this unit."
        _fake_status(page, connected=True, unit_on=False, power_control=True)
        _refuse_power(page, 409, reason)
        _open_control(page)
        button = page.locator('.power-btn[data-action="power-hold"]')
        expect(button).to_have_text("Power on")  # the faked status has landed
        button.click()
        expect(page.locator("#toasts .toast.bad")).to_have_text(reason)


class TestPowerNotAvailable:
    def test_view_only_with_note_and_no_write(self, dashboard_page: Page):
        page = dashboard_page
        _fake_status(page, connected=True, unit_on=True, power_control=False)
        seen = _refuse_power(page, 500, "must not be called")
        _open_control(page)
        button = page.locator(".power-btn.view-only")
        expect(button).to_have_text("Powered on")
        expect(button).to_have_attribute("aria-disabled", "true")
        expect(button).to_have_attribute("aria-describedby", "power-unavailable-note")
        expect(page.locator("#power-unavailable-note")).to_have_text(POWER_UNAVAILABLE_NOTE)
        expect(page.locator('[data-action="power-hold"]')).to_have_count(0)

        # aria-disabled (not disabled) on purpose: a tap still explains why.
        button.click(force=True)
        expect(_toasts(page).filter(has_text=POWER_UNAVAILABLE_NOTE)).to_have_count(1)
        expect(page.locator("#toasts .toast.bad")).to_have_count(0)
        assert seen == []

    def test_explanation_toast_stays_readable_and_dismisses(self, dashboard_page: Page):
        """Error and explanation toasts last >= 60 ms per character (never
        under 3.5 s) and a click dismisses them (UX guidelines, #433)."""
        page = dashboard_page
        _fake_status(page, connected=True, unit_on=True, power_control=False)
        _open_control(page)
        page.locator(".power-btn.view-only").click(force=True)
        note = _toasts(page).filter(has_text=POWER_UNAVAILABLE_NOTE)
        expect(note).to_have_count(1)
        assert int(note.get_attribute("data-duration-ms")) >= max(3500, 60 * len(POWER_UNAVAILABLE_NOTE))
        note.click()
        expect(note).to_have_count(0)

    def test_view_only_reads_as_status_not_button(self, dashboard_page: Page):
        page = dashboard_page
        _fake_status(page, connected=True, unit_on=True, power_control=False)
        _open_control(page)
        button = page.locator(".power-btn.view-only")
        expect(button).to_have_css("font-weight", "400")
        expect(button).to_have_css("background-color", "rgba(0, 0, 0, 0)")
        assert button.bounding_box()["height"] >= 44

    def test_disconnected_stays_unavailable(self, dashboard_page: Page):
        page = dashboard_page
        _fake_status(page, connected=False, unit_on=False, power_control=False)
        _open_control(page)
        button = page.locator(".power-btn")
        expect(button).to_have_text("Unavailable")
        expect(button).to_be_disabled()
        expect(page.locator("#power-unavailable-note")).to_have_count(0)


# ---------------------------------------------------------------------------
# Every other writing control on the Control page (#433 audit): mode,
# setpoints and advanced parameters. A refusal shows an error toast, never the
# success toast, and the page's state is unchanged.
# ---------------------------------------------------------------------------

REJECTED = "The heat pump didn't accept the change."


def _refuse_put(page: Page, pattern: str, status: int = 502, body=None) -> list:
    """Refuse PUTs to ``pattern``; let other methods through. Returns PUTs seen."""
    seen = []

    def handler(route):
        if route.request.method != "PUT":
            route.continue_()
            return
        seen.append(route.request.post_data)
        route.fulfill(status=status, content_type="application/json",
                      body=json.dumps(body if body is not None
                                      else {"success": False, "error": REJECTED}))
    page.route(pattern, handler)
    return seen


def _set_range(form, value):
    rng = form.locator('input[type="range"]')
    rng.evaluate("(el, v) => { el.value = v; el.dispatchEvent(new Event('input', {bubbles: true}));"
                 " el.dispatchEvent(new Event('change', {bubbles: true})); }", str(value))


class TestOtherControlsRefused:
    def test_mode_refused(self, dashboard_page: Page):
        page = dashboard_page
        _fake_status(page, connected=True)
        _open_control(page)
        before = page.evaluate("state.hp.mode")
        value = page.locator(".mode-btn:not(.active)").first.get_attribute("data-value")
        target = page.locator(f'.mode-btn[data-value="{value}"]')
        seen = _refuse_put(page, "**/api/heatpump/mode")
        target.click()
        expect(page.locator("#toasts .toast.bad")).to_have_text(REJECTED)
        assert len(seen) == 1
        expect(_toasts(page).filter(has_text="Mode changed")).to_have_count(0)
        assert page.evaluate("state.hp.mode") == before
        expect(target).not_to_have_class(re.compile(r"\bactive\b"))

    def _setpoint_refused(self, page: Page, status: int, body=None):
        _fake_status(page, connected=True)
        _open_control(page)
        before = page.evaluate("JSON.stringify(state.hp.setpoints)")
        form = page.locator('form[data-form="setpoint"][data-key="hot_water"]')
        rng = form.locator('input[type="range"]')
        lo, hi, cur = (float(rng.get_attribute(a)) for a in ("min", "max", "value"))
        _set_range(form, lo if cur != lo else hi)
        seen = _refuse_put(page, "**/api/heatpump/setpoints", status, body)
        form.locator('button[type="submit"]').click()
        expect(page.locator("#toasts .toast.bad")).to_be_visible()
        assert len(seen) == 1
        expect(_toasts(page).filter(has_text="Setpoint saved")).to_have_count(0)
        assert page.evaluate("JSON.stringify(state.hp.setpoints)") == before

    def test_setpoint_refused(self, dashboard_page: Page):
        self._setpoint_refused(dashboard_page, 502)
        expect(dashboard_page.locator("#toasts .toast.bad")).to_have_text(REJECTED)

    def test_setpoint_200_success_false_is_an_error(self, dashboard_page: Page):
        """Older firmware's 200 {success:false} is a failure too."""
        self._setpoint_refused(dashboard_page, 200, {"success": False})

    def test_advanced_parameter_refused(self, dashboard_page: Page):
        page = dashboard_page
        _fake_status(page, connected=True)
        _open_control(page)
        form = page.locator('form[data-form="ap"]:has(input[type="range"]):not(:has(input[name="flag"]))').first
        key = form.get_attribute("data-key")
        form.locator("xpath=ancestor::details").locator("summary").click()
        before = page.evaluate("k => JSON.stringify(state.params[k])", key)
        rng = form.locator('input[type="range"]')
        lo, hi, cur = (float(rng.get_attribute(a)) for a in ("min", "max", "value"))
        _set_range(form, lo if cur != lo else hi)
        seen = _refuse_put(page, "**/api/heatpump/advanced/*")
        form.locator('button[type="submit"]').click()
        expect(page.locator("#toasts .toast.bad")).to_have_text(REJECTED)
        assert len(seen) == 1
        expect(_toasts(page).filter(has_text="Parameter saved")).to_have_count(0)
        assert page.evaluate("k => JSON.stringify(state.params[k])", key) == before
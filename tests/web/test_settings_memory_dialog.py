"""Settings-memory dialog fits short viewports (#461).

The newer-format Defaults dialog is the tallest one. It used to overflow an
860 px window: the title was cut off and the buttons couldn't be reached.
/api/status is faked with page.route, so this runs on any bench without
touching the device's settings memory.
"""

import pytest
from playwright.sync_api import Page, expect

NEWER = {
    "mode": "degraded",
    "reason": "new_version",
    "new_version": True,
    "persistent": False,
    "has_store": True,
    "backup_available": True,
    "lost": 0,
    "lost_names": [],
    "dropped_groups": [],
}


@pytest.fixture(autouse=True)
def _drop_routes_on_teardown(page: Page):
    """Unroute before the page closes so an in-flight poll can't throw."""
    yield
    page.unroute_all(behavior="ignoreErrors")


def _fake_newer_format(page: Page):
    def patch(route):
        resp = route.fetch()
        body = resp.json()
        body["nvs_recovery"] = NEWER
        route.fulfill(response=resp, json=body)
    page.route("**/api/status", patch)
    # Never download the real image from a test.
    page.route("**/api/diagnostics/nvs-image",
               lambda route: route.fulfill(status=404, body=""))


def _in_view(page: Page, selector: str) -> dict:
    return page.evaluate(
        """sel => { const r = document.querySelector(sel).getBoundingClientRect();
                    return { top: r.top, bottom: r.bottom, vh: window.innerHeight }; }""",
        selector)


@pytest.mark.parametrize("size", [(1280, 600), (390, 600)], ids=["desk", "phone"])
def test_newer_format_dialog_scrolls_and_opens_at_title(dashboard_page: Page, size):
    page = dashboard_page
    page.set_viewport_size({"width": size[0], "height": size[1]})
    _fake_newer_format(page)

    banner = page.locator('[data-testid="settings-memory-banner"]').first
    expect(banner).to_be_visible(timeout=15000)  # next status poll applies the fake
    banner.click()

    dialog = page.locator('[data-testid="settings-memory-dialog"]')
    expect(dialog).to_be_visible()
    expect(page.locator('[data-testid="settings-memory-newer-warning"]')).to_be_visible()

    # The case under test really overflows: the dialog is capped and scrolls.
    dims = dialog.evaluate("d => ({ sh: d.scrollHeight, ch: d.clientHeight, top: d.scrollTop })")
    assert dims["sh"] > dims["ch"], f"dialog does not overflow at {size}: {dims}"
    assert dims["top"] == 0, f"dialog opened scrolled down: {dims}"
    box = _in_view(page, '[data-testid="settings-memory-dialog"]')
    assert box["top"] >= 0 and box["bottom"] <= box["vh"] + 1, f"dialog exceeds viewport: {box}"

    # The title is on screen when it opens.
    title = _in_view(page, "#sm-title")
    assert title["top"] >= 0 and title["bottom"] <= title["vh"], f"title not in view: {title}"

    # Every button can be reached and receives the click.
    download = dialog.locator('[data-testid="settings-backup-download"]')
    if download.count():
        download.click(trial=True)
    close = dialog.locator('[data-action="settings-memory-close"]')
    close.click(trial=True)
    close.click()
    expect(dialog).to_be_hidden()

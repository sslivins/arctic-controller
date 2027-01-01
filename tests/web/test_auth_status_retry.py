"""The first /api/auth/status fetch survives a lost response.

After a Wi-Fi blip the controller can lose a response; lwIP resends it only
after its retransmit timeout (~3 s, doubling), which used to leave the page
blank. init() now gives up after 4 s and asks again on a fresh connection, up
to three attempts, then shows the "Controller unavailable" toast.
"""

import re

from conftest import _ensure_auth_disabled
from playwright.sync_api import Page, expect


def _unanswered(page: Page, count: int) -> list:
    """Leave the first ``count`` /api/auth/status requests unanswered."""
    seen = []

    def handler(route):
        seen.append(route.request.url)
        if len(seen) > count:
            route.continue_()
        # else: never answered, like a response lost on the way

    page.route("**/api/auth/status", handler)
    return seen


def test_a_lost_auth_status_response_is_retried(page: Page, base_url: str):
    _ensure_auth_disabled(base_url)
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    seen = _unanswered(page, 1)
    page.goto(base_url, wait_until="domcontentloaded")
    # One 4 s timeout, then the retry draws the shell.
    expect(page.locator(".rail, .login-card").first).to_be_visible(timeout=9000)
    assert len(seen) == 2
    expect(page.locator(".toast", has_text="Controller unavailable")).to_have_count(0)
    assert errors == []


def test_auth_status_gives_up_after_three_attempts(page: Page, base_url: str):
    _ensure_auth_disabled(base_url)
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    seen = _unanswered(page, 1000)
    page.goto(base_url, wait_until="domcontentloaded")
    expect(page.locator(".toast.bad", has_text=re.compile(r"^Controller unavailable"))).to_be_visible(timeout=16000)
    assert len(seen) == 3
    expect(page.locator(".rail")).to_have_count(0)
    assert errors == []

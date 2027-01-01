"""The first /api/auth/status fetch survives a lost response.

After a Wi-Fi blip the controller can lose a response; lwIP resends it only
after its retransmit timeout (~3 s, doubling), which used to leave the page
blank. init() now gives up after 4 s and asks again on a fresh connection, up
to three attempts, then shows the "Controller unavailable" toast.
"""

import json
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


def _answer_with(page: Page, status: int) -> list:
    """Answer every /api/auth/status with ``status`` and a JSON error body."""
    seen = []

    def handler(route):
        seen.append(route.request.url)
        route.fulfill(status=status, content_type="application/json",
                      body=json.dumps({"error": "x", "session_valid": True}))

    page.route("**/api/auth/status", handler)
    return seen


def test_a_401_shows_the_sign_in_page_without_a_retry(page: Page, base_url: str):
    # Before the retry, a 401 with a JSON body left loggedIn false: the sign-in
    # page with no toast. Its body must not be read as auth state
    # (session_valid: true above), and a 401 is not retried.
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    seen = _answer_with(page, 401)
    # Taking the body as "signed in" would draw the dashboard and load it.
    loads = []
    page.on("request", lambda r: "/api/" in r.url and "/api/auth/status" not in r.url
            and loads.append(r.url))
    with page.expect_response("**/api/auth/status"):
        page.goto(base_url, wait_until="domcontentloaded")
    expect(page.locator(".login-card")).to_be_visible(timeout=5000)
    page.wait_for_load_state("networkidle")
    assert loads == []
    expect(page.locator(".rail")).to_have_count(0)
    expect(page.locator(".toast", has_text="Controller unavailable")).to_have_count(0)
    assert len(seen) == 1
    assert errors == []


def test_a_server_error_is_not_read_as_auth_state(page: Page, base_url: str):
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    seen = _answer_with(page, 500)
    page.goto(base_url, wait_until="domcontentloaded")
    expect(page.locator(".toast.bad", has_text="Controller unavailable: HTTP 500")).to_be_visible(timeout=5000)
    expect(page.locator(".login-card")).to_be_visible()
    expect(page.locator(".rail")).to_have_count(0)
    assert len(seen) == 1
    assert errors == []

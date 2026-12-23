"""Top-layer (dialog) compositing in screenshots is test-firmware only (#433).

Production /api/screenshot must behave as in 3.16.0: no extra ~3.5 MiB PSRAM
buffer and no second render under the LVGL lock. The header refuses to
compile outside CONFIG_TEST_ENDPOINTS (so the production build is itself the
check), and every include and call site must sit inside a
CONFIG_TEST_ENDPOINTS block.
"""

import re
from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
MAIN = ROOT / "main"
HEADER = MAIN / "screenshot_top_layer.h"
USES = re.compile(r'#include\s+"screenshot_top_layer\.h"|screenshot_(take|blend)_top_layer\s*\(')


def _test_endpoints_guarded_lines(text):
    """Yield (line_no, line, guarded) with guarded=True inside an
    #if/#ifdef CONFIG_TEST_ENDPOINTS block (its #else branch is unguarded)."""
    stack = []  # one bool per open #if: True if this branch is the test-only one
    for n, line in enumerate(text.splitlines(), 1):
        s = line.strip()
        if re.match(r"#\s*if(n?def)?\b", s):
            stack.append(bool(re.match(r"#\s*(ifdef\s+|if\s+(defined\s*\(?\s*)?)CONFIG_TEST_ENDPOINTS\b", s)))
            continue
        if re.match(r"#\s*(else|elif)\b", s) and stack:
            stack[-1] = False
            continue
        if re.match(r"#\s*endif\b", s) and stack:
            stack.pop()
            continue
        yield n, line, any(stack)


def test_header_refuses_production_builds():
    text = HEADER.read_text(encoding="utf-8")
    assert re.search(r"#ifndef\s+CONFIG_TEST_ENDPOINTS\s*\n\s*#error", text), \
        "screenshot_top_layer.h must #error outside CONFIG_TEST_ENDPOINTS"


def test_every_use_is_test_firmware_only():
    users = []
    for path in sorted(MAIN.rglob("*.c*")) + sorted(MAIN.rglob("*.h")):
        if path == HEADER:
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for n, line, guarded in _test_endpoints_guarded_lines(text):
            if USES.search(line):
                users.append(path.name)
                assert guarded, f"{path.relative_to(ROOT)}:{n} composites outside CONFIG_TEST_ENDPOINTS"
    # The API screenshot handlers and the test endpoint still use it on testfw.
    assert "api_server.cpp" in users and "test_endpoints.cpp" in users


def test_guard_scanner_rejects_an_unguarded_use():
    sample = "#ifdef CONFIG_TEST_ENDPOINTS\na();\n#else\nscreenshot_take_top_layer(1, 2, 0);\n#endif\n"
    flagged = [n for n, line, g in _test_endpoints_guarded_lines(sample) if USES.search(line) and not g]
    assert flagged == [4]

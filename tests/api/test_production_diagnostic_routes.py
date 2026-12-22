"""Guard the raw register diagnostics that production firmware must ship.

GET /api/heatpump/raw and GET /api/heatpump/windows give full register
snapshots (including registers the codec doesn't decode yet) from fielded
units, which is how intermittent unit faults such as P06 are diagnosed. They
used to be compiled only into CONFIG_TEST_ENDPOINTS builds, so the device
suite (which runs test firmware) could never notice them missing from a
release. This host-side check reads main/api_server.cpp and fails if either
route, or its handler, moves back under a test-only guard, stops being
GET-only, or stops checking authentication first.
"""

import re
from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
API_SERVER = ROOT / "main" / "api_server.cpp"

ROUTES = {
    "/api/heatpump/raw": "heatpump_raw_handler",
    "/api/heatpump/windows": "heatpump_windows_handler",
}

TEST_ONLY_SYMBOL = "CONFIG_TEST_ENDPOINTS"


def _guards_per_line(lines):
    """Return, for each line, the list of preprocessor conditions it sits in.

    Each condition is a string such as ``CONFIG_TEST_ENDPOINTS`` (``#ifdef``),
    ``!CONFIG_TEST_ENDPOINTS`` (``#ifndef`` or the ``#else`` of an ``#ifdef``)
    or the raw expression of an ``#if``/``#elif``.
    """
    stack = []
    out = []
    for line in lines:
        d = line.strip()
        m = re.match(r"#\s*(ifdef|ifndef|if|elif|else|endif)\b\s*(.*)", d)
        if m:
            kind, arg = m.group(1), m.group(2).split("//")[0].strip()
            if kind == "ifdef":
                stack.append(arg)
            elif kind == "ifndef":
                stack.append("!" + arg)
            elif kind == "if":
                stack.append(arg)
            elif kind == "elif":
                stack[-1] = "elif:" + arg
            elif kind == "else":
                top = stack[-1]
                stack[-1] = top[1:] if top.startswith("!") else "!" + top
            elif kind == "endif":
                stack.pop()
        out.append(list(stack))
    assert not stack, "unbalanced #if/#endif in api_server.cpp"
    return out


def _test_only(guards):
    """True if any enclosing condition requires the test-endpoint build."""
    for g in guards:
        if TEST_ONLY_SYMBOL in g and not g.startswith("!"):
            return True
    return False


@pytest.fixture(scope="module")
def source():
    text = API_SERVER.read_text(encoding="utf-8")
    lines = text.splitlines()
    return text, lines, _guards_per_line(lines)


@pytest.mark.parametrize("uri", sorted(ROUTES))
def test_route_registered_in_production(source, uri):
    text, lines, guards = source
    m = re.search(
        r"httpd_uri_t\s+(\w+)\s*=\s*\{[^}]*?\.uri\s*=\s*\"" + re.escape(uri) + r"\"(?P<body>[^}]*)\};",
        text,
        re.DOTALL,
    )
    assert m, f"{uri} is not registered in api_server.cpp"
    body = m.group(0)
    assert re.search(r"\.method\s*=\s*HTTP_GET\b", body), f"{uri} must be GET-only"
    assert f".handler = {ROUTES[uri]}" in re.sub(r"\s+", " ", body)

    line_no = text.count("\n", 0, m.start())
    assert not _test_only(guards[line_no]), (
        f"{uri} is registered under {guards[line_no]}; it must ship in production firmware"
    )
    reg = re.search(r"REGISTER_URI\(\s*" + re.escape(m.group(1)) + r"\s*\)", text[m.end():])
    assert reg, f"{uri} is declared but never registered"
    reg_line = text.count("\n", 0, m.end() + reg.start())
    assert not _test_only(guards[reg_line]), (
        f"REGISTER_URI for {uri} is under {guards[reg_line]}"
    )
    # Exactly one registration: a second, test-only copy would hide a missing
    # production one from the device suite.
    assert len(re.findall(r'\.uri\s*=\s*"' + re.escape(uri) + '"', text)) == 1


@pytest.mark.parametrize("handler", sorted(ROUTES.values()))
def test_handler_compiled_in_production_and_checks_auth_first(source, handler):
    text, lines, guards = source
    m = re.search(
        r"^static esp_err_t " + handler + r"\(httpd_req_t\* req\)\s*\{", text, re.MULTILINE
    )
    assert m, f"{handler} definition not found"
    line_no = text.count("\n", 0, m.start())
    assert not _test_only(guards[line_no]), (
        f"{handler} is compiled only under {guards[line_no]}"
    )
    # Any forward declaration must be visible to the production build too.
    for decl in re.finditer(
        r"^static esp_err_t " + handler + r"\(httpd_req_t\* req\);", text, re.MULTILINE
    ):
        decl_line = text.count("\n", 0, decl.start())
        assert not _test_only(guards[decl_line]), (
            f"{handler} is declared only under {guards[decl_line]}"
        )
    # The first statement must be the API-key/session check that answers 401.
    first = text[m.end(): m.end() + 200]
    assert re.match(
        r"\s*if \(!check_api_auth\(req\)\) \{\s*send_json_error\(req, \"401 Unauthorized\"",
        first,
    ), f"{handler} must check authentication before doing anything else"


def test_guard_parser_catches_test_only_registration():
    """The guard tracker flags a route wrapped in #ifdef CONFIG_TEST_ENDPOINTS."""
    sample = [
        "#ifdef CONFIG_TEST_ENDPOINTS",
        "x",
        "#else",
        "y",
        "#endif",
        "#ifndef CONFIG_TEST_ENDPOINTS",
        "z",
        "#endif",
        "w",
    ]
    g = _guards_per_line(sample)
    assert _test_only(g[1])
    assert not _test_only(g[3])
    assert not _test_only(g[6])
    assert not _test_only(g[8])

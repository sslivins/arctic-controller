"""Fault-capture API contract (#429): the documented response schemas in
docs/openapi.yaml accept the shapes the firmware emits (list pages, complete
and truncated downloads, the degraded/busy errors), and the test route is
documented in tests/device/openapi-test.yaml. The device suite checks the live
responses with schemathesis; this runs on the host with no device."""

from __future__ import annotations

import copy
from pathlib import Path

import jsonschema
import pytest
import yaml

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
SPEC = yaml.safe_load((ROOT / "docs" / "openapi.yaml").read_text(encoding="utf-8"))
TEST_SPEC = yaml.safe_load((ROOT / "tests" / "device" / "openapi-test.yaml").read_text(encoding="utf-8"))
LIST = "/api/heatpump/fault-captures"
ONE = "/api/heatpump/fault-captures/{id}"


def _resolve(node, spec):
    """Inline $refs and turn OpenAPI 3.0 `nullable` into JSON Schema."""
    if isinstance(node, dict):
        if "$ref" in node:
            ref = node["$ref"].lstrip("#/").split("/")
            target = spec
            for part in ref:
                target = target[part]
            return _resolve(target, spec)
        out = {k: _resolve(v, spec) for k, v in node.items() if k not in ("example", "nullable")}
        if node.get("nullable"):
            t = out.get("type")
            if isinstance(t, str):
                out["type"] = [t, "null"]
            if "enum" in out and None not in out["enum"]:
                out["enum"] = list(out["enum"]) + [None]
        return out
    if isinstance(node, list):
        return [_resolve(v, spec) for v in node]
    return node


def _schema(path: str, status: str) -> dict:
    resp = SPEC["paths"][path]["get"]["responses"][status]
    resp = _resolve(resp, SPEC)
    return resp["content"]["application/json"]["schema"]


def _strict(schema: dict) -> dict:
    """Reject properties the spec doesn't name, so the doc can't drift from
    the firmware's field names silently."""
    s = copy.deepcopy(schema)

    def walk(n):
        if isinstance(n, dict):
            if n.get("type") in ("object", ["object", "null"]) and "properties" in n:
                n.setdefault("additionalProperties", False)
            for v in n.values():
                walk(v)
        elif isinstance(n, list):
            for v in n:
                walk(v)

    walk(s)
    return s


SUMMARY = {
    "id": 3, "code": "P06", "site": 11, "trip_unix": 1766400000, "synced": True, "episode": 2,
    "newest": True, "kind": "full", "frames": 600, "bytes": 81920, "open": False, "complete": True,
    "damaged": False, "close_reason": "post_done", "pre_s": 300, "post_s": 300, "expiry_unknown": False,
    "format": 2, "role": "latest", "verified": True, "protected": True,
    "groups": [
        {"code": "P06", "episode_id": 129, "first_unix": 1766397120, "role": "latest", "legacy": False, "captured": [20],
         "ledger": {"trips": 20, "last_unix": 1766400000, "not_recorded": 0}},
        {"code": "lockout_set", "episode_id": 193, "first_unix": 0, "role": "onset", "legacy": False, "captured": [1],
         "ledger": None},
    ],
}
# A capture written by 3.17.0, read by 3.17.1 (#449).
LEGACY_SUMMARY = dict(SUMMARY, id=1, kind="summary", format=1, role="legacy", verified=False, protected=False,
                      close_reason="truncated_no_space",
                      groups=[{"code": "P06", "episode_id": None, "first_unix": None, "role": "legacy", "legacy": True,
                               "captured": [], "ledger": None}])

LIST_PAGE = {
    "available": True, "reason": None, "ready": True, "recording": True, "gate": "valid",
    "region": {"size": 4194304, "used": 81920, "free": 4112384},
    "capture_count": 40, "early_evictions": 0, "expired": 0, "dropped": 0, "suppressed": 1,
    "gate_dropped": 0, "producer_drops": 0, "ring_overruns": 0, "trip_queue_drops": 0, "op_errors": 0,
    "read_errors": 0, "region_ops": 12, "writer_stack_free": 1720,
    "unstored_no_space": 1, "truncated_no_space": 0, "unattributed_drops": 0, "episodes_uncaptured": 1,
    "stale_deleted": 17, "verified": 39, "verify_failures": 0, "ledger_appends": 5, "orphan_ledgers": 0,
    "codes": [{"code": "P06", "suppressed": 0, "unstored_no_space": 1, "queue_drops": 0,
               "unattributed_drops": 0, "episodes_uncaptured": 1, "truncated_no_space": 0}],
    "unstored": [{"code": "E49", "trips": 2, "first_unix": 1766400000, "last_unix": 1766400100,
                  "unstored_no_space": 2}],
    "config": {"pre_s": 300, "post_s": 300, "frame_ms": 1000, "keyframe_s": 60},
    "total": 40, "offset": 32, "limit": 32, "captures": [SUMMARY] * 7 + [LEGACY_SUMMARY],
}

LEGACY_LIST = {
    "available": False, "reason": "partition_table", "ready": False, "recording": False,
    "gate": "unknown", "region": {"size": 0, "used": 0, "free": 0}, "capture_count": 0,
    "config": {"pre_s": 300, "post_s": 300, "frame_ms": 1000, "keyframe_s": 60},
    "total": 0, "offset": 0, "limit": 32, "captures": [],
}

FRAME = {"t_ms": -1000, "unix": 1766399999, "mask": 3, "connected": True, "base": 0, "count": 3,
         "regs": [0, 65535, 12]}
DOWNLOAD = {
    "id": 3,
    "header": {"code": "P06", "site": 11, "trip_unix": 1766400000, "synced": True, "kind": "full",
               "fw": "3.17.0", "pre_s": 300, "post_s": 300, "episode": 2, "complete": True,
               "damaged": False, "open": False, "format": 2, "role": "latest", "verified": True,
               "groups": SUMMARY["groups"],
               "episodes": [{"code": "P06", "episode_id": 129, "first_unix": 1766397120, "kept": [1, 2, 3],
                             "trips": 20, "last_unix": 1766400000, "not_recorded": 0,
                             "captured": [1, 2, 3, 20]}]},
    "frames": [
        FRAME,
        {"t_ms": 0, "marker": {"kind": "trigger", "code": "P06", "site": 11}},
        {"t_ms": 400, "gap_ms": 4000, "reason": "bus"},
        dict(FRAME, t_ms=4400, unix=None, connected=False),
    ],
    "end": {"frames": 2, "truncated": False, "reason": None},
}


def test_list_page_matches_schema():
    jsonschema.validate(LIST_PAGE, _strict(_schema(LIST, "200")))
    jsonschema.validate(LEGACY_LIST, _strict(_schema(LIST, "200")))


def test_list_is_paged():
    params = {p["name"]: p for p in SPEC["paths"][LIST]["get"]["parameters"]}
    assert params["offset"]["schema"]["minimum"] == 0
    assert params["limit"]["schema"]["maximum"] == 64
    schema = _schema(LIST, "200")
    for key in ("total", "offset", "limit"):
        assert key in schema["properties"]


def test_list_rejects_undocumented_field():
    bad = dict(LIST_PAGE, surprise=1)
    with pytest.raises(jsonschema.ValidationError):
        jsonschema.validate(bad, _strict(_schema(LIST, "200")))


@pytest.mark.parametrize("reason", [None, "damaged", "evicted", "timeout", "aborted", "preempted", "read_error"])
def test_download_end_reasons(reason):
    doc = copy.deepcopy(DOWNLOAD)
    doc["end"] = {"frames": 2, "truncated": reason is not None, "reason": reason}
    jsonschema.validate(doc, _strict(_schema(ONE, "200")))


def test_download_rejects_unknown_reason_and_missing_end():
    schema = _strict(_schema(ONE, "200"))
    doc = copy.deepcopy(DOWNLOAD)
    doc["end"]["reason"] = "send_error"
    with pytest.raises(jsonschema.ValidationError):
        jsonschema.validate(doc, schema)
    doc = copy.deepcopy(DOWNLOAD)
    del doc["end"]
    with pytest.raises(jsonschema.ValidationError):
        jsonschema.validate(doc, schema)


def test_download_errors_documented():
    responses = SPEC["paths"][ONE]["get"]["responses"]
    for status in ("400", "401", "404", "503"):
        assert status in responses
    unavailable = _resolve(responses["503"], SPEC)["content"]["application/json"]["schema"]
    jsonschema.validate({"available": False, "reason": "partition_table"}, unavailable)
    jsonschema.validate({"error": "another fault capture download is running"}, unavailable)
    assert "Retry-After" in responses["503"]["headers"]


def _firmware_fn(source: str, signature: str) -> str:
    start = source.index(signature)
    return source[start:source.index("\n}\n", start)]


def test_parameter_ranges_match_firmware_parser():
    """Every id/offset/limit the spec allows must get past the parser (an
    unknown id -> 404), and the parser must refuse what the spec excludes
    (400): schemathesis sends in-range edge values as positive data."""
    import re

    src = (ROOT / "main" / "api_server.cpp").read_text(encoding="utf-8").replace("\r\n", "\n")
    store = (ROOT / "main" / "fault_capture_store.h").read_text(encoding="utf-8")
    parser = _firmware_fn(src, "static bool fc_parse_u32(const char* p, const char* end, uint32_t lo, uint32_t hi, uint32_t* out)\n{")
    digits = int(re.search(r"end - p > (\d+)", parser).group(1))
    assert "uint64_t v" in parser and "v < lo || v > hi" in parser, "parser must bound in 64 bits"

    one = {p["name"]: p["schema"] for p in SPEC["paths"][ONE]["get"]["parameters"]}
    assert (one["id"]["minimum"], one["id"]["maximum"]) == (1, 2**32 - 1)
    id_fn = _firmware_fn(src, "static uint32_t fc_parse_id(httpd_req_t* req)\n{")
    assert "fc_parse_u32(slash + 1, uri + ulen, 1, UINT32_MAX" in id_fn
    assert digits >= len(str(one["id"]["maximum"])), "parser rejects in-range ids by length"

    lst = {p["name"]: p["schema"] for p in SPEC["paths"][LIST]["get"]["parameters"]}
    handler = _firmware_fn(src, "static esp_err_t fault_captures_list_handler(httpd_req_t* req)\n{")
    consts = {k: int(v) for k, v in re.findall(r"constexpr uint32_t (k\w+) = (\d+);", handler)}
    max_files = int(re.search(r"constexpr size_t kMaxFiles = (\d+);", store).group(1))
    assert "kMaxOffset = (uint32_t)fc::kMaxFiles" in handler
    consts["kMaxOffset"] = max_files
    table = dict((k, (int(lo), consts[hi])) for k, lo, hi in
                 re.findall(r'\{"(\w+)", (\d+), (k\w+), &\w+\}', handler))
    assert set(table) == {"offset", "limit"}, "query parameter table not found"
    for name, (lo, hi) in table.items():
        assert (lst[name]["minimum"], lst[name]["maximum"]) == (lo, hi), name
        assert lo <= lst[name]["default"] <= hi
        assert digits >= len(str(hi))
    assert lst["limit"]["default"] == consts["kDefaultLimit"]
    assert "atoi" not in handler, "list parameters must use the bounded parser"


def test_capture_config_route_documented():
    op = TEST_SPEC["paths"]["/api/test/fault-capture-config"]["post"]
    props = op["requestBody"]["content"]["application/json"]["schema"]["properties"]
    import re

    firmware = (ROOT / "main" / "test_endpoints.cpp").read_text(encoding="utf-8")
    start = firmware.index("fault_capture_config_post_handler(httpd_req_t* req)")
    body = firmware[start:firmware.index("cJSON_Delete(body);", start)]
    import re
    knobs = re.findall(r'\{"([a-z_]+)", &cfg\.', body)
    assert knobs, "knob table not found"
    assert set(knobs) | {"reset", "settle"} == set(props), "openapi-test.yaml fault-capture-config fields drifted"
    handler = firmware[start:firmware.index("static esp_err_t", start)]
    assert '"settle"' in handler and "fault_capture::test_settle_request()" in handler, "settle flag not handled"
    # The settle answer waits for the writer's acknowledgement on the
    # slow-request worker (not the server thread) and is 504 without it.
    assert "slow_request_reserve(" in handler and "slow_request_commit(" in handler
    finish = firmware[firmware.index("static esp_err_t fault_capture_settle_finish"):start]
    assert "fault_capture::test_settle_acked(" in finish and '"504 Gateway Timeout"' in finish
    assert {"200", "400", "503", "504"} <= {str(c) for c in op["responses"]}
    for k in knobs:
        lo, hi = re.search(r'\{"%s", &cfg\.\w+, (\d+), ([\d* ]+)\}' % k, body).groups()
        assert props[k]["minimum"] == int(lo)
        product = 1
        for factor in hi.split("*"):
            product *= int(factor)
        assert props[k]["maximum"] == product


def test_retention_fields_documented():
    """#449: roles, groups with the trip ledger and the per-code counters."""
    summary = _resolve(SPEC["components"]["schemas"]["FaultCaptureSummary"], SPEC)
    assert set(summary["properties"]["role"]["enum"]) >= {"onset", "latest", "other", "legacy"}
    assert "truncated_no_space" in summary["properties"]["close_reason"]["enum"]
    bad = copy.deepcopy(SUMMARY)
    bad["groups"][0]["role"] = "first"
    with pytest.raises(jsonschema.ValidationError):
        jsonschema.validate(bad, _strict(summary))
    props = _schema(LIST, "200")["properties"]
    for key in ("unstored_no_space", "truncated_no_space", "unattributed_drops", "codes", "unstored"):
        assert key in props, key
    # The firmware emits every documented list counter.
    src = (ROOT / "main" / "api_server.cpp").read_text(encoding="utf-8")
    for key in ("unstored_no_space", "truncated_no_space", "unattributed_drops", "episodes_uncaptured",
                "stale_deleted", "ledger_appends", "orphan_ledgers", r'\"codes\"', r'\"unstored\"'):
        assert key in src, key


def test_removed_knobs_and_demo_register_route():
    props = (TEST_SPEC["paths"]["/api/test/fault-capture-config"]["post"]["requestBody"]["content"]
             ["application/json"]["schema"]["properties"])
    for gone in ("rate_window_s", "max_full_starts", "summary_pre_s", "summary_post_s"):
        assert gone not in props, gone
    firmware = (ROOT / "main" / "test_endpoints.cpp").read_text(encoding="utf-8")
    assert '"/api/test/set-demo-register"' in firmware
    op = TEST_SPEC["paths"]["/api/test/set-demo-register"]["post"]
    body = op["requestBody"]["content"]["application/json"]["schema"]
    assert set(body["required"]) == {"addr", "value"}
    assert {"200", "400", "403"} <= {str(c) for c in op["responses"]}

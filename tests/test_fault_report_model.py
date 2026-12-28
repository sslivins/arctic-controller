"""Host-side tests for the fault report model (#454).

main/web/fault_report_model.js is the pure part of the History -> Faults report:
matching a fault to its capture, reading the download, coverage, the
changed-register diff and the "What happened" text. It runs in the dashboard
and in the report page; here it runs under node against API-shaped captures
(the same JSON /api/heatpump/fault-captures returns), including a real legacy
freeze-protection capture from a 3.17.1 unit.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[1]
MODEL = ROOT / "main" / "web" / "fault_report_model.js"
FIXTURES = Path(__file__).parent / "fault_report_fixtures"
NODE = shutil.which("node")

if NODE is None:
    if os.environ.get("CI"):
        pytest.fail("node is required for the fault report model tests (host-tests.yml sets it up)",
                    pytrace=False)
    pytest.skip("node is not installed", allow_module_level=True)

_DRIVER = """
const M = require(process.argv[1]);
let input = '';
process.stdin.on('data', d => input += d).on('end', () => {
  const { body, args } = JSON.parse(input);
  const fmt = {
    T: c => `${Math.round(c)} °C`,
    hm: u => new Date(u * 1000).toISOString().slice(11, 16),
    dur: s => s >= 60 ? `${Math.floor(s / 60)} min ${Math.round(s % 60)} s` : `${Math.round(s)} s`,
  };
  const out = new Function('M', 'A', 'fmt', body)(M, args, fmt);
  process.stdout.write(JSON.stringify(out === undefined ? null : out));
});
"""


def js(body: str, **args):
    """Runs ``body`` (a JS function body with M = model, A = args) under node."""
    r = subprocess.run([NODE, "-e", _DRIVER, str(MODEL)], input=json.dumps({"body": body, "args": args}),
                       capture_output=True, text=True, encoding="utf-8", timeout=60, check=False)
    assert r.returncode == 0, r.stderr
    return json.loads(r.stdout)


# ---- API-shaped capture builders ------------------------------------------

T0 = 1_800_000_000          # a synced trip time
COUNT = 143


def regs(**at: int) -> list[int]:
    out = [0] * COUNT
    for k, v in at.items():
        out[int(k[1:])] = v
    return out


def frame(t_ms: int, trip: int = T0, mask: int = 3, connected: bool = True, **at: int) -> dict:
    return {"t_ms": t_ms, "unix": trip + t_ms // 1000, "mask": mask, "connected": connected,
            "base": 0, "count": COUNT, "regs": regs(**at)}


def marker(t_ms: int, kind: str = "trigger", code: str = "P06") -> dict:
    return {"t_ms": t_ms, "marker": {"kind": kind, "code": code, "site": 6}}


def group(code="P06", first=T0, last=T0, trips=1, ep=64) -> dict:
    g = {"code": code, "episode_id": ep, "first_unix": first, "role": "onset", "legacy": False, "captured": [1]}
    g["ledger"] = None if last is None else {"trips": trips, "last_unix": last, "not_recorded": 0}
    return g


def entry(cid=5, code="P06", trip=T0, synced=True, groups=None, **kw) -> dict:
    """One /api/heatpump/fault-captures list entry."""
    e = {"id": cid, "code": code, "site": 6, "trip_unix": trip if synced else 0, "synced": synced,
         "episode": 1, "newest": True, "kind": "full", "frames": 600, "open": False, "complete": True,
         "damaged": False, "close_reason": "post_done", "pre_s": 300, "post_s": 300, "format": 2,
         "role": "onset", "verified": True, "groups": [group(code, trip)] if groups is None else groups}
    e.update(kw)
    return e


def download(e: dict, frames: list, trips=None, episodes=None, kind="full", end=True) -> dict:
    """One /api/heatpump/fault-captures/{id} body for list entry ``e``."""
    h = {"code": e["code"], "site": 6, "trip_unix": e["trip_unix"], "synced": e["synced"], "kind": kind,
         "fw": "3.18.0", "pre_s": e["pre_s"], "post_s": e["post_s"], "episode": 1, "complete": True,
         "damaged": False, "open": False, "format": 2, "role": "onset", "verified": True,
         "groups": e["groups"], "episodes": episodes or []}
    if trips is not None:
        h["trips"] = trips
    cap = {"id": e["id"], "header": h, "frames": frames}
    if end:
        cap["end"] = {"frames": sum(1 for f in frames if "regs" in f), "truncated": False, "reason": None}
    return cap


def steady(pre=300, post=300, trip=T0, step_ms=1000, **at) -> list:
    """Frames every ``step_ms`` from -pre to +post with a trigger marker at 0."""
    out = [frame(t, trip, **at) for t in range(-pre * 1000, 0, step_ms)]
    out.append(marker(0))
    out += [frame(t, trip, **at) for t in range(0, post * 1000 + 1, step_ms)]
    return out


def fault(code="P06", occurred=T0, cleared=None) -> dict:
    return {"code": code, "occurred": occurred, "cleared": cleared}


@pytest.fixture(scope="module")
def hp2():
    cap = json.loads((FIXTURES / "hp2_freeze_capture.json").read_text(encoding="utf-8"))
    lst = json.loads((FIXTURES / "hp2_freeze_list.json").read_text(encoding="utf-8"))
    return cap, lst


# ---- matching a fault to its capture --------------------------------------

@pytest.mark.parametrize("delta,match", [(0, True), (1, True), (2, False), (-1, False)])
def test_trigger_needs_same_code_and_time_within_one_second(delta, match):
    assert js("return M.isTrigger(A.f, A.c)", f=fault(occurred=T0 + delta), c=entry()) is match


def test_trigger_needs_the_same_code():
    assert js("return M.isTrigger(A.f, A.c)", f=fault("E49"), c=entry()) is False


def test_unsynced_capture_never_matches():
    """A capture taken before the clock was set has no trustworthy time."""
    e = entry(synced=False)
    got = js("return [M.candidates(A.f, [A.c]), M.rowState(A.f, {list: {available: true, captures: [A.c]}})]",
             f=fault(), c=e)
    assert got[0]["trigger"] is None and got[0]["list"] == []
    assert got[1] == {"kind": "ready", "fine": False, "capture": None}


def test_two_triggers_for_one_fault_are_ambiguous():
    got = js("return M.candidates(A.f, A.caps)", f=fault(), caps=[entry(1), entry(2)])
    assert got["ambiguous"] is True and got["trigger"] is None and got["list"] == []


def test_secondary_candidate_is_bounded_by_its_ledger():
    e = entry(groups=[group(last=T0 + 600, trips=3)])
    inside = js("return M.candidates(A.f, [A.c]).list.map(c => c.id)", f=fault(occurred=T0 + 500), c=e)
    after = js("return M.candidates(A.f, [A.c]).list.map(c => c.id)", f=fault(occurred=T0 + 900), c=e)
    assert inside == [5] and after == []


def test_missing_ledger_means_unknown_not_excluded():
    e = entry(groups=[group(last=None)])
    assert js("return M.candidates(A.f, [A.c]).list.map(c => c.id)", f=fault(occurred=T0 + 5000), c=e) == [5]


def test_capture_after_the_fault_is_not_a_candidate():
    e = entry(trip=T0 + 100)
    assert js("return M.candidates(A.f, [A.c]).list", f=fault(), c=e) == []


def test_other_code_capture_is_a_candidate_only_through_its_groups():
    with_group = entry(code="E49", groups=[group("E49"), group("P06", first=T0 + 10, last=T0 + 200)])
    without = entry(cid=6, code="E49", groups=[group("E49", last=T0 + 900)])
    got = js("return M.candidates(A.f, A.caps).list.map(c => c.id)", f=fault(occurred=T0 + 100),
             caps=[with_group, without])
    assert got == [5]


def test_secondary_marker_after_the_original_post_window_is_found():
    """An extended capture holds a later trip past its descriptor's post_s."""
    e = entry(groups=[group(last=T0 + 420, trips=2)])
    frames = steady(post=480) + [marker(420_000, "extend")]
    got = js("return M.selectTrip(A.f, A.cap, [])", f=fault(occurred=T0 + 420), cap=download(e, frames))
    assert got["t_ms"] == 420_000 and got["kind"] == "extend"


def test_near_miss_marker_is_rejected():
    e = entry(groups=[group(last=T0 + 420, trips=2)])
    frames = steady(post=480) + [marker(420_000, "extend")]
    got = js("return M.selectTrip(A.f, A.cap, [])", f=fault(occurred=T0 + 423), cap=download(e, frames))
    assert got == {"none": "not_found"}


def test_marker_of_another_code_is_not_a_match():
    e = entry(groups=[group(last=T0 + 420, trips=2)])
    frames = steady(post=480) + [marker(420_000, "marker", "E49")]
    assert js("return M.selectTrip(A.f, A.cap, [])", f=fault(occurred=T0 + 420),
              cap=download(e, frames)) == {"none": "not_found"}


def test_clock_step_between_trip_and_fault_declines_the_match():
    e = entry(groups=[group(last=T0 + 420, trips=2)])
    frames = steady(post=480) + [marker(420_000, "extend")]
    events = [{"type": "system_start", "timestamp": T0 + 200}]
    assert js("return M.selectTrip(A.f, A.cap, A.ev)", f=fault(occurred=T0 + 420), cap=download(e, frames),
              ev=events) == {"none": "clock"}


def test_unsynced_download_is_never_searched():
    e = entry(synced=False)
    assert js("return M.selectTrip(A.f, A.cap, [])", f=fault(), cap=download(e, steady())) == {"none": "unsynced"}


def test_trip_position_comes_from_the_files_own_trips():
    e = entry(groups=[group(last=T0 + 420, trips=4)])
    frames = steady(post=480) + [marker(420_000, "extend")]
    trips = [{"record": 0, "code": "P06", "episode_id": 64, "ordinal": 2},
             {"record": 1, "code": "P06", "episode_id": 64, "ordinal": 3}]
    eps = [{"code": "P06", "episode_id": 64, "first_unix": T0 - 900, "kept": [5], "trips": 4, "captured": [2, 3]}]
    cap = download(e, frames, trips=trips, episodes=eps)
    got = js("const s = M.selectTrip(A.f, A.cap, []); return M.tripPosition(A.cap, s)",
             f=fault(occurred=T0 + 420), cap=cap)
    assert got["n"] == 3 and got["of"] == 4


def test_trip_position_is_unknown_when_trips_do_not_line_up():
    e = entry()
    trips = [{"record": 0, "code": "E49", "episode_id": 64, "ordinal": 1}]
    eps = [{"code": "P06", "episode_id": 64, "trips": 1}]
    cap = download(e, steady(), trips=trips, episodes=eps)
    assert js("return M.tripPosition(A.cap, M.selectTrip(A.f, A.cap, []))", f=fault(), cap=cap) is None


def test_trip_position_is_unknown_without_trips():
    cap = download(entry(), steady())
    assert js("return M.tripPosition(A.cap, M.selectTrip(A.f, A.cap, []))", f=fault(), cap=cap) is None


# ---- row states -------------------------------------------------------------

def test_row_states():
    lst = {"available": True, "captures": [entry(), entry(cid=7, code="E49", trip=T0 + 5000, open=True,
                                                          groups=[group("E49", T0 + 5000)])]}
    got = js("""return [
      M.rowState({code: 'P06', occurred: 0}, A.ctx),
      M.rowState({code: 'P06', occurred: A.t0 - 100}, Object.assign({}, A.ctx, {earliest: A.t0})),
      M.rowState({code: 'P06', occurred: A.t0}, A.ctx),
      M.rowState({code: 'E49', occurred: A.t0 + 5000}, A.ctx),
      M.rowState({code: 'P02', occurred: A.t0}, A.ctx),
      M.rowState({code: 'P06', occurred: A.t0}, {list: {available: false, reason: 'partition_table'}}),
    ].map(s => ({kind: s.kind, fine: s.fine ?? null, id: s.capture ? s.capture.id : null, readyAt: s.readyAt ?? null}))""",
             ctx={"list": lst}, t0=T0)
    assert got[0]["kind"] == "no_time"
    assert got[1]["kind"] == "expired"
    assert got[2] == {"kind": "ready", "fine": True, "id": 5, "readyAt": None}
    assert got[3] == {"kind": "pending", "fine": None, "id": 7, "readyAt": T0 + 5300}
    assert got[4]["kind"] == "ready" and got[4]["fine"] is False        # no capture: 30 s history
    assert got[5]["kind"] == "ready" and got[5]["fine"] is False        # store unavailable


# ---- reading the download ---------------------------------------------------

def test_real_legacy_freeze_capture(hp2):
    """A 3.17.1 freeze-protection capture (no trips[]) still reads and decodes."""
    cap, lst = hp2
    summary = lst["captures"][0]
    f = {"code": "freeze_protection", "occurred": summary["trip_unix"]}
    got = js("""const p = M.parseCapture(JSON.stringify(A.cap));
      const sel = M.selectTrip(A.f, p.cap, []);
      const dec = M.decodeFrames(p.cap, sel);
      const cov = M.coverage(dec, p.cap, A.s, sel, {frame_ms: 1000});
      return {cut: p.cut, valid: M.validEnvelope(p.cap, A.s), sel, frames: dec.frames.length, cov,
        changed: M.changedRegisters(dec, null, -300, 300).rows.length,
        pos: M.tripPosition(p.cap, sel), p06: M.isTrigger({code: 'P06', occurred: A.f.occurred}, A.s)}""",
             cap=cap, s=summary, f=f)
    assert got["cut"] is False and got["valid"] is True
    assert got["sel"]["kind"] == "trigger" and got["sel"]["t_ms"] == 0
    assert got["frames"] == 353
    assert got["cov"]["full"] is True and got["cov"]["pre"] >= 298 and got["cov"]["post"] >= 298
    assert got["changed"] > 0
    assert got["pos"] is None                       # no trips[] before 3.18.0
    assert got["p06"] is False                      # a freeze capture is never a P06 report


def test_interrupted_stream_salvages_only_whole_frames(hp2):
    cap, lst = hp2
    text = json.dumps(cap, separators=(",", ":"))
    cut = text[: int(len(text) * 0.6)]
    got = js("""const p = M.parseCapture(A.t);
      const sel = M.selectTrip(A.f, p.cap, []);
      const dec = M.decodeFrames(p.cap, sel);
      return {cut: p.cut, end: p.cap.end, n: dec.frames.length, whole: dec.frames.every(f => f.regs.length === 143),
              valid: M.validEnvelope(p.cap, A.s), cov: M.coverage(dec, p.cap, A.s, sel, {frame_ms: 1000})}""",
             t=cut, s=lst["captures"][0], f={"code": "freeze_protection", "occurred": cap["header"]["trip_unix"]})
    assert got["cut"] is True and got["end"] is None
    assert 0 < got["n"] < 353 and got["whole"] is True
    assert got["valid"] is True
    assert got["cov"]["full"] is False and got["cov"]["cut"] is True and got["cov"]["reason"] == "interrupted"


def test_body_without_frames_is_not_a_capture():
    assert js("return M.parseCapture(A.t)", t='{"error":"busy"') is None
    assert js("return M.parseCapture(A.t)", t="<html>") is None


def test_envelope_must_be_the_listed_capture(hp2):
    cap, lst = hp2
    s = dict(lst["captures"][0])
    other = dict(s, id=4)
    moved = dict(s, trip_unix=s["trip_unix"] + 60)
    got = js("return [M.validEnvelope(A.c, A.a), M.validEnvelope(A.c, A.b), M.validEnvelope({id: 3}, A.s)]",
             c=cap, a=other, b=moved, s=s)
    assert got == [False, False, False]


def test_truncated_capture_reports_actual_coverage():
    e = entry()
    frames = steady(post=120)
    cap = download(e, frames)
    cap["end"] = {"frames": 420, "truncated": True, "reason": "no_space"}
    got = js("""const sel = M.selectTrip(A.f, A.cap, []); const dec = M.decodeFrames(A.cap, sel);
      return M.coverage(dec, A.cap, A.s, sel, {frame_ms: 1000})""", f=fault(), cap=cap, s=e)
    assert got["full"] is False and got["post"] == 120 and got["want_post"] == 300 and got["reason"] == "no_space"


def test_normal_sample_cadence_is_full_coverage():
    """Frames every 1.7 s (the bus refresh rate) still reach the window ends."""
    e = entry()
    cap = download(e, steady(step_ms=1700))
    got = js("""const sel = M.selectTrip(A.f, A.cap, []); const dec = M.decodeFrames(A.cap, sel);
      return [M.coverage(dec, A.cap, A.s, sel, {frame_ms: 1000}), dec.gaps.length]""", f=fault(), cap=cap, s=e)
    assert got[0]["full"] is True and got[1] == 0


def test_gap_next_to_the_trip_is_reported():
    e = entry()
    frames = [f for f in steady() if not ("regs" in f and -4000 < f["t_ms"] < 8000)]
    cap = download(e, frames)
    got = js("""const sel = M.selectTrip(A.f, A.cap, []); const dec = M.decodeFrames(A.cap, sel);
      return [dec.gaps, M.coverage(dec, A.cap, A.s, sel, {frame_ms: 1000}).gaps]""", f=fault(), cap=cap, s=e)
    assert got[0] == [{"start": -4, "end": 8, "reason": "missed"}] and got[1] == 1


def test_stale_and_disconnected_values_are_not_used():
    e = entry()
    frames = [frame(-2000, r44=236), frame(-1000, mask=1, r44=200), frame(0, connected=False, r44=201),
              marker(0), frame(1000, mask=0, r44=202)]
    got = js("""const dec = M.decodeFrames(M.parseCapture(JSON.stringify(A.cap)).cap, {t_ms: 0});
      return M.fineSamples(dec, null, -10, 10).map(s => s.suc)""", cap=download(e, frames))
    assert got == [-20, None, None, None]


# ---- registers that changed -------------------------------------------------

def test_changed_register_diff():
    e = entry()
    catalog = {"registers": [{"addr": 44, "scale": 1, "signed": True, "name": "Suction temperature", "unit": "°C"}],
               "bits": [{"addr": 36, "bit": 0, "name": "Lockout"}],
               "windows": [{"bit": 1, "base": 0, "count": 50}, {"bit": 0, "base": 50, "count": 58}]}
    frames = []
    for t in range(-30, 31):
        at = {"r44": 236 if t < 5 else 230, "r36": 1 if t >= 0 else 0, "r30": 7 if t < -2 else 9, "r12": 3}
        frames.append(frame(t * 1000, **at))
        if t == 0:
            frames.append(marker(0))
    got = js("""const dec = M.decodeFrames(A.cap, {t_ms: 0});
      const d = M.changedRegisters(dec, A.cat, -30, 30);
      return {rows: d.rows.map(r => ({addr: r.addr, bit: r.bit, name: r.name, before: r.before, at: r.at,
        changes: r.changes, near: r.near, v: M.regValue(r, r.before)})), unchanged: d.unchanged}""",
             cap=download(e, frames), cat=catalog)
    rows = {(r["addr"], r["bit"]): r for r in got["rows"]}
    assert set(rows) == {(30, None), (36, 0), (44, None)}
    assert rows[(44, None)]["name"] == "Suction temperature" and rows[(44, None)]["v"] == -20
    assert rows[(44, None)]["near"] == 5 and rows[(44, None)]["changes"] == 1
    assert rows[(36, 0)]["name"] == "Lockout" and rows[(36, 0)]["before"] == 0 and rows[(36, 0)]["at"] == 1
    assert rows[(30, None)]["name"] is None             # undocumented: listed by address
    assert got["unchanged"] == 108 - 3


# ---- what happened ------------------------------------------------------------

def _story(f, events, samples, fine=True, eventsFrom=None):
    return js("""const st = M.story({fault: A.f, trip: A.f.occurred, events: A.ev, samples: A.s, eventsFrom: A.from});
      return {st, text: M.summary(A.f, st, A.f.occurred, A.fine, fmt)}""",
              f=f, ev=events, s=samples, fine=fine, **{"from": eventsFrom})


SAMPLES = [{"t": -1, "air": -12, "suc": -20, "dis": 50, "hz": 60, "eev2": 40}]


def test_summary_text():
    f = fault(occurred=T0, cleared=T0 + 120)
    ev = [{"type": "compressor_on", "timestamp": T0 - 600}, {"type": "compressor_off", "timestamp": T0 + 2},
          {"type": "compressor_on", "timestamp": T0 + 300}]
    got = _story(f, ev, SAMPLES)
    assert got["text"] == ("P06 stopped the heat pump at 08:00, 10 min 0 s into a run at -12 °C outdoors. "
                           "At the trip, suction was -20 °C and discharge 50 °C. "
                           "The compressor stopped 2 s later, the fault cleared after 2 min 0 s and "
                           "the heat pump started again at 08:05.")


def test_summary_without_capture_says_about():
    f = fault(occurred=T0)
    got = _story(f, [{"type": "compressor_on", "timestamp": T0 - 600}], SAMPLES, fine=False)
    assert "about 10 min 0 s into a run" in got["text"]


def test_later_recurrence_is_not_attributed_to_this_trip():
    """The restart after a later P06 belongs to that trip, not this one."""
    f = fault(occurred=T0, cleared=T0 + 120)
    ev = [{"type": "compressor_on", "timestamp": T0 - 600},
          {"type": "error_appeared", "fault_code": "P06", "timestamp": T0 + 200},
          {"type": "compressor_on", "timestamp": T0 + 400}]
    got = _story(f, ev, SAMPLES)
    assert got["st"]["cleared"] == T0 + 120 and got["st"]["restart"] is None


def test_clear_after_a_later_recurrence_is_not_this_trips():
    f = fault(occurred=T0, cleared=T0 + 500)
    ev = [{"type": "error_appeared", "fault_code": "P06", "timestamp": T0 + 200}]
    assert _story(f, ev, SAMPLES)["st"]["cleared"] is None


def test_run_start_before_the_logged_window_is_not_claimed():
    f = fault(occurred=T0)
    ev = [{"type": "compressor_on", "timestamp": T0 - 2400}]
    got = _story(f, ev, SAMPLES, eventsFrom=T0 - 1800)
    assert got["st"]["on"] is None and "into a run" not in got["text"]


def test_fault_while_compressor_off():
    got = _story(fault(), [], [{"t": -1, "air": 3, "hz": 0}])
    assert got["text"] == "P06 appeared at 08:00 at 3 °C outdoors, while the compressor was off."


# ---- the report page ----------------------------------------------------------

def test_embedded_json_cannot_end_its_script_element():
    hostile = {"label": "</script><script>alert(1)</script><!-- & \u2028\u2029"}
    got = js("const s = M.embedJson(A.d); return {s, back: JSON.parse(s)}", d=hostile)
    assert "<" not in got["s"] and ">" not in got["s"] and "&" not in got["s"]
    assert "\u2028" not in got["s"] and "\u2029" not in got["s"]
    assert got["back"] == hostile


def test_embedded_script_cannot_close_early():
    got = js("return M.embedScript(A.s)", s="a='</SCRIPT>'; b='<!--'; c='</script'")
    assert "</script" not in got.lower() and "<!--" not in got


def test_model_source_is_safe_to_inline():
    """The model is inlined into index.html inside a script element."""
    src = MODEL.read_text(encoding="utf-8").lower()
    assert "</script" not in src and "<!--" not in src

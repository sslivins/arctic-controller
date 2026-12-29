// Fault report model (#454). Pure functions, no DOM and no network: used by
// the dashboard (index.html), inside the report page itself, and by the host
// tests under node (tests/test_fault_report_model.py).
(function (root) {
'use strict';

// Capture frames hold one byte per register. Signed registers are int8.
const S8 = v => v > 127 && v <= 255 ? v - 256 : v;
// The register windows if the catalog doesn't say (mask bit -> addresses).
const WINDOWS = [{ bit: 1, base: 0, count: 50 }, { bit: 0, base: 50, count: 58 }];
// Event types after which the wall clock may have stepped. The event log has
// no time-sync event yet, so a restart is the only one recorded today.
const CLOCK_EVENTS = new Set(['system_start', 'time_synced', 'clock_changed']);
// Registers behind the chart lines and tiles: address, scale, signed.
const LINES = {
  dis: [45, 1, true], suc: [44, 1, true], coil: [43, 1, true], air: [41, 1, true],
  inl: [40, 1, true], outl: [39, 1, true], hz: [48, 1, false], fan: [53, 10, false],
  eev: [47, 10, false], eev2: [98, 10, false], amps: [50, 1, false], vdc: [51, 10, false]
};
const GAP_S = 3;           // a step longer than this between frames is a gap
const NEAR_S = 2;          // diff columns take the nearest fresh value within this

// ---- which faults can have a report (R3, R4) ----

// What the Faults row (or the active-fault card) offers. ctx: { earliest
// (temperature-history `earliest`, undefined when unknown), list (capture list
// or null), matched (what a report built from this list found: { id, data },
// or null) }. `data` labels what this row's own report will contain:
//   'fine'   second-by-second data: a report found it, or the fault is the
//            only candidate's own trigger and that capture closed whole;
//   'maybe'  1-3 unverified candidates: a report has to look;
//   'coarse' 30-second history only.
function rowState(f, ctx) {
  if (!f.occurred) return { kind: 'no_time' };
  if (ctx.earliest != null && f.occurred < ctx.earliest) return { kind: 'expired' };
  const caps = ctx.list && ctx.list.available ? ctx.list.captures || [] : [];
  const m = candidates(f, caps);
  const open = m.trigger && m.trigger.open ? m.trigger : null;
  if (open) return { kind: 'pending', capture: open, readyAt: open.trip_unix + (open.post_s || 0) };
  const n = (m.trigger ? 1 : 0) + m.list.length;
  const was = ctx.matched && (ctx.matched.id == null || caps.some(c => c.id === ctx.matched.id)) ? ctx.matched : null;
  let data = 'coarse';
  if (was) data = was.data;
  else if (m.ambiguous || !n || n > 3) data = 'coarse';
  else if (n === 1 && m.trigger && m.trigger.complete && !m.trigger.damaged && m.trigger.frames > 0) data = 'fine';
  else data = 'maybe';
  return { kind: 'ready', data, capture: m.trigger, active: !!f.active };
}

// ---- matching a fault to its capture (R1) ----

const synced = c => !!(c && c.synced && c.trip_unix > 0);
// The capture's own trigger is this fault: same code, both clocks set, and the
// fault time 0-1 s after the trip (both truncated to seconds in one pass).
function isTrigger(f, c) {
  if (!f.occurred || !synced(c) || c.code !== f.code) return false;
  const d = f.occurred - c.trip_unix;
  return d >= 0 && d <= 1;
}
// Captures that may hold the fault's trip: the trigger (if exactly one) and
// other files to download and search, newest first. A file triggered by
// another code counts when one of its episode groups has this code.
function candidates(f, captures) {
  const out = [], trig = [];
  if (!f.occurred) return { trigger: null, ambiguous: false, list: out };
  for (const c of captures || []) {
    if (isTrigger(f, c)) { trig.push(c); continue; }
    if (!synced(c) || c.trip_unix > f.occurred + 1) continue;
    const groups = c.groups && c.groups.length ? c.groups.filter(g => g.code === f.code) : (c.code === f.code ? [null] : []);
    if (!groups.length) continue;
    if (c.format >= 2) {
      // An absent ledger means the bounds are unknown: keep the file.
      const fits = groups.some(g => !g || ((g.first_unix == null || g.first_unix - 1 <= f.occurred)
        && (!g.ledger || g.ledger.last_unix == null || f.occurred <= g.ledger.last_unix + 1)));
      if (!fits) continue;
    } else if (c.trip_unix < f.occurred - 3600) continue;
    out.push(c);
  }
  out.sort((a, b) => b.trip_unix - a.trip_unix || b.id - a.id);
  return { trigger: trig.length === 1 ? trig[0] : null, ambiguous: trig.length > 1, list: trig.length > 1 ? [] : out };
}
function clockStepBetween(events, a, b) {
  const lo = Math.min(a, b), hi = Math.max(a, b);
  return (events || []).some(e => CLOCK_EVENTS.has(e.type) && e.timestamp >= lo && e.timestamp <= hi);
}
// Finds the fault's trip inside a downloaded capture. Returns { t_ms, kind },
// or { none: reason, conclusive }. The trigger needs only the header; a later
// trip needs its own marker in what was received: est = trip_unix + t_ms/1000
// and the fault time within (-1, +2) s of it. `conclusive` is true only when
// the stream provably holds no such marker: it ended whole, or the received
// frames already run past the fault time (frames arrive in time order).
// `cut`: the body was cut, salvaged, or ended with end.truncated.
// A trip counts only once the stream provably covers its whole matching
// interval (it ended whole, or the received frames run past fault time + 2 s):
// until then another qualifying marker could still follow ('incomplete').
// The trigger is one hit among the others: a same-code marker that also
// qualifies makes the file ambiguous.
function selectTrip(f, cap, events, cut) {
  const h = cap && cap.header;
  if (!h || !synced(h) || !f.occurred) return { none: 'unsynced', conclusive: false };
  const fr = cap.frames || [];
  const hits = [];
  if (isTrigger(f, h)) hits.push({ t_ms: 0, kind: 'trigger' });
  for (const m of fr) {
    if (!m || !m.marker || m.marker.code !== f.code || m.marker.kind === 'trigger') continue;
    const d = f.occurred - (h.trip_unix + m.t_ms / 1000);
    if (d > -1 && d < 2) hits.push({ t_ms: m.t_ms, kind: m.marker.kind });
  }
  // A clean trailer on a still-open file only ends the prefix written so far:
  // only frames that reach past the fault settle it.
  const whole = !cut && !h.open && !!cap.end && cap.end.truncated === false;
  let last = null;
  for (const x of fr) if (x && x.t_ms != null && (last == null || x.t_ms > last)) last = x.t_ms;
  const settled = whole || (last != null && last >= (f.occurred - h.trip_unix + 2) * 1000);
  if (hits.length > 1) return { none: 'ambiguous', conclusive: false };
  if (!hits.length) return { none: 'not_found', conclusive: settled };
  if (!settled) return { none: 'incomplete', conclusive: false };
  if (hits[0].kind !== 'trigger' && clockStepBetween(events, h.trip_unix, f.occurred)) return { none: 'clock', conclusive: false };
  return hits[0];
}
// One list entry's state: changes when the file grows, closes or is replaced.
const captureFp = c => [c.id, c.trip_unix, c.code, !!c.open, !!c.complete, !!c.damaged, c.frames | 0, c.bytes | 0,
  JSON.stringify(c.groups || null)].join(':');
// What a match depends on: every candidate file for the fault and its state
// in the list. A report's result stands only while this is unchanged (a file
// that gains a marker, closes, is replaced, or a new competitor appears all
// change it).
function candidateSig(f, captures) {
  const m = candidates(f, captures);
  return (m.ambiguous ? 'A|' : '') + (m.trigger ? [m.trigger] : []).concat(m.list).map(captureFp).join('|');
}
// "Trip n of N": n from this file's own trips[] entry for the selected trip
// (same code, trip time within a second; exactly one such entry and exactly
// one such marker), N from the episode ledger. Null otherwise.
function tripPosition(cap, sel, code) {
  const h = cap.header || {}, trips = h.trips;
  if (!Array.isArray(trips) || sel == null || sel.t_ms == null) return null;
  const near = x => x && Math.abs(x.t_ms - sel.t_ms) <= 1000;
  const mine = trips.filter(t => t && t.code === code && typeof t.t_ms === 'number' && near(t));
  if (mine.length !== 1) return null;
  const marks = (cap.frames || []).filter(x => x && x.marker && x.marker.code === code && near(x));
  if (sel.kind !== 'trigger' && marks.length !== 1) return null;
  const t = mine[0];
  if (!t.ordinal) return null;
  const ep = (h.episodes || []).find(e => e.code === t.code && e.episode_id === t.episode_id);
  if (!ep || !ep.trips || t.ordinal > ep.trips) return null;
  return { n: t.ordinal, of: ep.trips, first: ep.first_unix || null, captured: ep.captured || [] };
}

// ---- reading the download (R5) ----

// Parses a download body. A body cut mid-stream (no `end`, not valid JSON) is
// salvaged: the header plus every whole frame before the cut. Frames are only
// sent once their checksums verify, so what is salvaged is real data.
function parseCapture(text) {
  try { const cap = JSON.parse(text); return { cap, cut: false }; } catch (e) { /* salvage below */ }
  const at = text.indexOf(',"frames":[');
  if (at < 0) return null;
  let cap;
  try { cap = JSON.parse(text.slice(0, at) + '}'); } catch (e) { return null; }
  cap.frames = [];
  cap.end = null;
  let i = at + 11, depth = 0, start = -1, str = false;
  for (; i < text.length; i++) {
    const ch = text[i];
    if (str) { if (ch === '\\') i++; else if (ch === '"') str = false; continue; }
    if (ch === '"') str = true;
    else if (ch === '{') { if (!depth++) start = i; }
    else if (ch === '}' && depth && !--depth) {
      try { cap.frames.push(JSON.parse(text.slice(start, i + 1))); } catch (e) { break; }
    } else if (ch === ']' && !depth) break;
  }
  return { cap, cut: true };
}
// The download is the capture the list described.
function validEnvelope(cap, summary) {
  return !!(cap && cap.header && Array.isArray(cap.frames) && cap.id === summary.id
    && cap.header.code === summary.code && cap.header.trip_unix === summary.trip_unix);
}
// Register frames relative to the selected trip, plus gaps: gap entries, and
// any step longer than GAP_S between connected frames (a stretch where the
// heat pump was disconnected is a gap too).
function decodeFrames(cap, sel) {
  const off = sel.t_ms || 0, frames = [], gaps = [];
  for (const x of cap.frames || []) {
    if (!x) continue;
    if (Array.isArray(x.regs)) frames.push({ t: (x.t_ms - off) / 1000, mask: x.mask | 0, conn: x.connected !== false && (x.mask | 0) !== 0, base: x.base | 0, regs: x.regs });
    else if (x.gap_ms != null) gaps.push({ start: (x.t_ms - off) / 1000, end: (x.t_ms + x.gap_ms - off) / 1000, reason: x.reason || '' });
  }
  const conn = frames.filter(x => x.conn);
  for (let k = 1; k < conn.length; k++) {
    const a = conn[k - 1].t, b = conn[k].t;
    if (b - a > GAP_S && !gaps.some(g => g.start <= a + 1 && g.end >= b - 1)) gaps.push({ start: a, end: b, reason: 'missed' });
  }
  gaps.sort((a, b) => a.start - b.start);
  return { frames, gaps };
}
// The selected trip has usable readings: a connected frame within GAP_S of it.
function usableAt(dec) {
  return dec.frames.some(x => x.conn && Math.abs(x.t) <= GAP_S);
}
// The raw value of `addr` in a frame if it is fresh there: its window
// refreshed in that frame and the unit was connected. Otherwise null.
function fresh(fr, addr, windows) {
  if (!fr.conn) return null;
  const w = (windows || WINDOWS).find(x => addr >= x.base && addr < x.base + x.count);
  if (!w || !(fr.mask & (1 << w.bit))) return null;
  const v = fr.regs[addr - fr.base];
  return v == null ? null : v;
}
// What the report shows of the capture around the selected trip: connected
// frames inside the report's window (REPORT_S either side of the trip) only.
// `full` only when the capture closed normally, connected frames reach both
// ends of what the recording could hold inside that window (allowing for the
// normal sampling interval) and no gap longer than GAP_S falls inside it.
// `post_s` is the capture's configured window after a trip, kept apart.
const REPORT_S = 300;
function coverage(dec, cap, summary, sel, cfg) {
  const h = cap.header || {};
  const fr = dec.frames.filter(x => x.conn && x.t >= -REPORT_S && x.t <= REPORT_S);
  const frameMs = (cfg && cfg.frame_ms) || 1000;
  const first = fr.length ? fr[0].t : null, last = fr.length ? fr[fr.length - 1].t : null;
  const post = h.post_s || 0, pre = h.pre_s || 0, tol = (2 * frameMs + 1000) / 1000;
  // The recording starts pre_s before its trigger, which is t_ms before this trip.
  const t0 = sel && sel.t_ms ? sel.t_ms / 1000 : 0;
  const wantPre = Math.min(REPORT_S, pre + t0), wantPost = Math.min(REPORT_S, post);
  const lo = first == null ? 0 : first, hi = last == null ? 0 : last;
  const longGaps = dec.gaps.filter(g => g.end - g.start > GAP_S && g.end > lo && g.start < hi);
  const closed = !!(summary && summary.complete && !summary.open && !summary.damaged) && !!cap.end && cap.end.truncated === false;
  const reaches = last != null && last >= wantPost - tol && first != null && first <= Math.min(0, -wantPre + tol);
  return {
    pre: first == null ? 0 : Math.max(0, Math.round(-first)), post: last == null ? 0 : Math.max(0, Math.floor(last)),
    want_pre: wantPre, want_post: wantPost, post_s: post, gaps: longGaps.length, full: closed && reaches && !longGaps.length && usableAt(dec),
    open: !!(summary && summary.open), cut: !cap.end, reason: cap.end ? cap.end.reason || null : 'interrupted',
    summary: h.kind === 'summary', short: post < REPORT_S, kind: h.kind || 'full'
  };
}
function registerInfo(catalog, addr) {
  const r = catalog && (catalog.registers || []).find(x => x.addr === addr);
  return r || null;
}
// Per-second chart samples from fresh register values; null where not fresh.
function fineSamples(dec, catalog, from, to) {
  const wins = catalog && catalog.windows || WINDOWS;
  return dec.frames.filter(fr => fr.t >= from && fr.t <= to).map(fr => {
    const s = { t: fr.t };
    for (const [k, [addr, scale, signed]] of Object.entries(LINES)) {
      const raw = fresh(fr, addr, wins), r = registerInfo(catalog, addr);
      const sc = r && r.scale != null ? r.scale : scale, sg = r && r.signed != null ? r.signed : signed;
      s[k] = raw == null ? null : (sg ? S8(raw) : raw) * sc;
    }
    return s;
  });
}
// 30-second telemetry (deci-units) as chart samples relative to the trip.
function telemetrySamples(samples, trip) {
  const d = v => v == null ? null : v / 10;
  return (samples || []).map(s => ({ t: s.t - trip, conn: s.conn !== false, mode: s.mode, run: !!s.run,
    dis: d(s.dis), suc: d(s.suc), coil: d(s.coil), air: d(s.air), inl: d(s.in), outl: d(s.out),
    hz: d(s.hz), fan: s.fan == null ? null : s.fan, eev: s.eev == null ? null : s.eev, eev2: s.eev2 == null ? null : s.eev2,
    amps: d(s.amps), vdc: d(s.vdc) }));
}

// ---- registers that changed ----

// One row per changed register, or per changed bit of a register with named
// bits. Values are raw; the renderer formats them with the row's metadata.
function changedRegisters(dec, catalog, from, to) {
  const wins = catalog && catalog.windows || WINDOWS;
  const frames = dec.frames.filter(fr => fr.t >= from && fr.t <= to);
  const bitsAt = new Map();
  for (const b of (catalog && catalog.bits) || []) {
    if (!bitsAt.has(b.addr)) bitsAt.set(b.addr, new Map());
    bitsAt.get(b.addr).set(b.bit, b);
  }
  const rows = [];
  let checked = 0;
  for (const w of wins) for (let addr = w.base; addr < w.base + w.count; addr++) {
    const series = [];
    for (const fr of frames) { const v = fresh(fr, addr, wins); if (v != null) series.push([fr.t, v]); }
    if (!series.length) continue;
    checked++;
    const named = bitsAt.get(addr), reg = registerInfo(catalog, addr);
    if (named && !(reg && reg.name)) {
      let any = false;
      for (let bit = 0; bit < 16; bit++) {
        const s = series.map(([t, v]) => [t, (v >> bit) & 1]);
        if (s.every(p => p[1] === s[0][1])) continue;
        any = true;
        const b = named.get(bit);
        rows.push(row(addr, bit, b ? b.name : null, b ? b.code || null : null, { bit: true }, s));
      }
      if (!any) continue;
    } else {
      if (series.every(p => p[1] === series[0][1])) continue;
      rows.push(row(addr, null, reg && reg.name || null, reg && reg.code || null, reg || {}, series));
    }
  }
  const regsChanged = new Set(rows.map(r => r.addr)).size;
  return { rows, unchanged: checked - regsChanged };
}
function nearest(series, t) {
  let best = null;
  for (const p of series) if (Math.abs(p[0] - t) <= NEAR_S && (!best || Math.abs(p[0] - t) < Math.abs(best[0] - t))) best = p;
  return best ? best[1] : null;
}
function row(addr, bit, name, code, meta, series) {
  let changes = 0, near = null;
  for (let k = 1; k < series.length; k++) if (series[k][1] !== series[k - 1][1]) {
    changes++;
    if (near == null || Math.abs(series[k][0]) < Math.abs(near)) near = series[k][0];
  }
  const last = series[series.length - 1];
  return { addr, bit, name, code, unit: meta.unit || null, scale: meta.scale == null ? 1 : meta.scale, signed: !!meta.signed,
    isBit: bit != null, before: nearest(series, -10), at: nearest(series, 0),
    after: last[0] >= 298 ? nearest(series, 300) : null, changes, near: near == null ? null : Math.round(near), series };
}
// A raw register value as a number in its unit (null stays null).
function regValue(r, raw) {
  if (raw == null) return null;
  if (r.isBit) return raw;
  return (r.signed ? S8(raw) : raw) * r.scale;
}

// ---- what happened (R8) ----

// Facts for the summary, from the events and the samples. Only supported
// observations: compressor state at the trip is from a fresh speed reading
// (within maxAge s of the trip) or the event log, else unknown (null), never
// assumed off. Nothing is attributed to this trip past the next appearance of
// the same code: no stop, clear or restart. A restart counts only after this
// row's own `cleared`, inside the logged window.
function story(o) {
  const { fault, trip, events, samples, eventsFrom } = o;
  const maxAge = o.maxAge == null ? 60 : o.maxAge;
  const ev = (events || []).slice().sort((a, b) => a.timestamp - b.timestamp);
  const covered = t => eventsFrom == null || t >= eventsFrom;
  const nextSame = ev.find(e => e.type === 'error_appeared' && e.fault_code === fault.code && e.timestamp > trip + 1);
  const limit = nextSame ? nextSame.timestamp : Infinity;
  let on = null, offBefore = null;
  for (const e of ev) {
    if (e.timestamp > trip) break;
    if (e.type === 'compressor_on') { on = e; offBefore = null; }
    else if (e.type === 'compressor_off') { offBefore = e; on = null; }
  }
  const off = ev.find(e => e.type === 'compressor_off' && e.timestamp >= trip && e.timestamp <= trip + 600 && e.timestamp < limit) || null;
  const cleared = fault.cleared && fault.cleared >= trip && fault.cleared <= limit ? fault.cleared : null;
  let restart = null;
  if (cleared && covered(trip)) {
    const r = ev.find(e => e.type === 'compressor_on' && e.timestamp > cleared);
    if (r && r.timestamp < limit) restart = r;
  }
  const before = (samples || []).filter(s => s.t <= 0 && s.t >= -maxAge);
  const pick = k => { for (let i = before.length - 1; i >= 0; i--) if (before[i][k] != null) return before[i][k]; return null; };
  const pre = {};
  for (const k of Object.keys(LINES)) pre[k] = pick(k);
  // The aux (EVI) valve: the last move before the trip and its peak in the 5 minutes before.
  const aux = (samples || []).filter(s => s.t <= 0 && s.t > -300 && s.eev2 != null);
  let auxT = null;
  for (let i = aux.length - 1; i > 0; i--) if (aux[i].eev2 !== aux[i - 1].eev2) { auxT = aux[i].t; break; }
  const peak = aux.length ? Math.max(...aux.map(s => s.eev2)) : null;
  // The log's state at the trip: a run in progress (true), stopped (false) or unknown.
  const logged = on && covered(on.timestamp) ? true : offBefore && covered(offBefore.timestamp) ? false : null;
  let running = pre.hz != null ? pre.hz > 0 : logged;
  // The reading and the log disagree (a run that was just ending): unknown.
  if (logged != null && running !== logged) running = null;
  return { on: on && covered(on.timestamp) ? on.timestamp : null, off: off ? off.timestamp : null, cleared,
    restart: restart ? restart.timestamp : null, pre, auxT, auxPeak: peak, running };
}
// The "What happened" text. fmt: { T(celsius), hm(unix), dur(seconds) }.
// Numbers keep their units on the same line (no-break spaces).
function summary(f, st, trip, fine, fmt) {
  const about = fine ? '' : 'about ';
  const out = [];
  const air = st.pre.air != null ? `at ${fmt.T(st.pre.air)} outdoors` : null;
  if (st.running === true) {
    const into = st.on != null ? `, ${about}${fmt.dur(trip - st.on)} into a run` : '';
    out.push(`${f.code} appeared at ${fmt.hm(trip)} while the compressor was running${into}${air ? `, ${air}` : ''}.`);
  } else if (st.running === false) out.push(`${f.code} appeared at ${fmt.hm(trip)} while the compressor was off${air ? `, ${air}` : ''}.`);
  else out.push(`${f.code} appeared at ${fmt.hm(trip)}${air ? ` ${air}` : ''}.`);
  if (st.auxT != null && st.auxPeak != null && st.pre.eev2 != null && st.auxPeak > st.pre.eev2) {
    out.push(`${fine ? fmt.dur(-st.auxT) : `About ${Math.max(1, Math.round(-st.auxT / 60))}\u00a0min`} before, the aux EEV (EVI) had closed from ${st.auxPeak} to ${st.pre.eev2}\u00a0steps.`);
  }
  if (st.pre.suc != null && st.pre.dis != null) out.push(`At the trip, suction was ${fmt.T(st.pre.suc)} and discharge ${fmt.T(st.pre.dis)}.`);
  const tail = [];
  if (st.off != null && st.running !== false) tail.push(`the compressor stopped ${fmt.dur(st.off - trip)} later`);
  if (st.cleared != null) tail.push(`the fault cleared after ${fmt.dur(st.cleared - trip)}`);
  if (st.restart != null) tail.push(`the heat pump started again at ${fmt.hm(st.restart)}`);
  if (tail.length) {
    const s = tail.length > 1 ? `${tail.slice(0, -1).join(', ')} and ${tail[tail.length - 1]}` : tail[0];
    out.push(`${s[0].toUpperCase()}${s.slice(1)}.`);
  }
  return out.join(' ');
}

// ---- the report page (R7) ----

// JSON safe to place inside <script type="application/json">: no character
// that could end the element or start markup, and none that breaks JS.
function embedJson(data) {
  return JSON.stringify(data).replace(/[<>&\u2028\u2029]/g, c => `\\u${c.charCodeAt(0).toString(16).padStart(4, '0')}`);
}
// Script source safe inside a script element: no closing tag can end it early
// and no comment opener can switch the parser into escaped mode. (The patterns
// are written so this file contains neither sequence itself.)
function embedScript(src) {
  return String(src).replace(/<\/(script)/gi, '<\\/$1').replace(/<(!--)/g, '<\\$1');
}

const api = { S8, WINDOWS, LINES, REPORT_S, embedJson, embedScript, rowState, isTrigger, candidates, candidateSig, captureFp, clockStepBetween, selectTrip, tripPosition,
  parseCapture, validEnvelope, decodeFrames, usableAt, fresh, coverage, fineSamples, telemetrySamples, changedRegisters,
  regValue, story, summary };
if (typeof module === 'object' && module.exports) module.exports = api;
else root.FaultModel = api;
})(typeof globalThis !== 'undefined' ? globalThis : this);

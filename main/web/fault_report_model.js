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

// What the Faults row offers for a past fault. ctx: { earliest (temperature-
// history `earliest`, undefined when unknown), list (capture list or null) }.
function rowState(f, ctx) {
  if (!f.occurred) return { kind: 'no_time' };
  if (ctx.earliest != null && f.occurred < ctx.earliest) return { kind: 'expired' };
  const caps = ctx.list && ctx.list.available ? ctx.list.captures || [] : [];
  const m = candidates(f, caps);
  const open = m.trigger && m.trigger.open ? m.trigger : null;
  if (open) return { kind: 'pending', capture: open, readyAt: open.trip_unix + (open.post_s || 0) };
  return { kind: 'ready', fine: !!(m.trigger || m.list.length), capture: m.trigger };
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
// Finds the fault's trip inside a downloaded capture. Returns
// { t_ms, kind, index } (index: the marker's position in the stream), or
// { none: reason }. The trigger needs only the header; a later trip needs its
// own marker in what was received: est = trip_unix + t_ms/1000 and the fault
// time within (-1, +2) s of it.
function selectTrip(f, cap, events) {
  const h = cap && cap.header;
  if (!h || !synced(h) || !f.occurred) return { none: 'unsynced' };
  const markers = (cap.frames || []).filter(x => x && x.marker);
  if (isTrigger(f, h)) {
    const index = markers.findIndex(m => m.marker.kind === 'trigger');
    return { t_ms: 0, kind: 'trigger', index };
  }
  const hits = [];
  markers.forEach((m, index) => {
    if (m.marker.code !== f.code || m.marker.kind === 'trigger') return;
    const d = f.occurred - (h.trip_unix + m.t_ms / 1000);
    if (d > -1 && d < 2) hits.push({ t_ms: m.t_ms, kind: m.marker.kind, index });
  });
  if (hits.length > 1) return { none: 'ambiguous' };
  if (!hits.length) return { none: 'not_found' };
  if (clockStepBetween(events, h.trip_unix, f.occurred)) return { none: 'clock' };
  return hits[0];
}
// "Trip n of N": n from this file's own trips[] (paired with the k-th marker),
// N from the episode ledger. Null unless both are known and the list lines up.
function tripPosition(cap, sel) {
  const h = cap.header || {}, trips = h.trips, markers = (cap.frames || []).filter(x => x && x.marker);
  if (!Array.isArray(trips) || sel.index == null || sel.index < 0) return null;
  if (!trips.every(t => markers[t.record] && markers[t.record].marker.code === t.code)) return null;
  const t = trips.find(x => x.record === sel.index);
  if (!t || !t.ordinal) return null;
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
// Register frames relative to the selected trip, plus gaps (gap entries and
// steps longer than GAP_S between frames).
function decodeFrames(cap, sel) {
  const off = sel.t_ms || 0, frames = [], gaps = [];
  for (const x of cap.frames || []) {
    if (!x) continue;
    if (Array.isArray(x.regs)) frames.push({ t: (x.t_ms - off) / 1000, mask: x.mask | 0, conn: x.connected !== false && (x.mask | 0) !== 0, base: x.base | 0, regs: x.regs });
    else if (x.gap_ms != null) gaps.push({ start: (x.t_ms - off) / 1000, end: (x.t_ms + x.gap_ms - off) / 1000, reason: x.reason || '' });
  }
  for (let k = 1; k < frames.length; k++) {
    const a = frames[k - 1].t, b = frames[k].t;
    if (b - a > GAP_S && !gaps.some(g => g.start < b && g.end > a)) gaps.push({ start: a, end: b, reason: 'missed' });
  }
  gaps.sort((a, b) => a.start - b.start);
  return { frames, gaps };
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
// What the capture actually covers around the selected trip. `full` only when
// the capture closed normally and frames reach the end of the trip's window
// (allowing for the normal sampling interval).
function coverage(dec, cap, summary, sel, cfg) {
  const h = cap.header || {}, fr = dec.frames;
  const frameMs = (cfg && cfg.frame_ms) || 1000;
  const first = fr.length ? fr[0].t : null, last = fr.length ? fr[fr.length - 1].t : null;
  const post = h.post_s || 0, pre = h.pre_s || 0, tol = (2 * frameMs + 1000) / 1000;
  const longGaps = dec.gaps.filter(g => g.end - g.start > GAP_S && g.end > -pre && g.start < post);
  const closed = !!(summary && summary.complete && !summary.open && !summary.damaged) && !!cap.end && cap.end.truncated === false;
  const reaches = last != null && last >= post - tol && first != null && first <= Math.min(0, -pre + tol);
  return {
    pre: first == null ? 0 : Math.max(0, Math.round(-first)), post: last == null ? 0 : Math.max(0, Math.floor(last)),
    want_pre: pre, want_post: post, gaps: longGaps.length, full: closed && reaches && fr.some(x => x.t >= 0),
    open: !!(summary && summary.open), cut: !cap.end, reason: cap.end ? cap.end.reason || null : 'interrupted',
    summary: h.kind === 'summary', short: post < 300, kind: h.kind || 'full'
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

// Facts for the summary, from the events and the samples. Only the row's own
// `cleared` counts; a restart is the first compressor start after it and
// before the next trip of the same code, and only inside the logged window.
function story(o) {
  const { fault, trip, events, samples, eventsFrom } = o;
  const ev = (events || []).slice().sort((a, b) => a.timestamp - b.timestamp);
  const covered = t => eventsFrom == null || t >= eventsFrom;
  let on = null;
  for (const e of ev) if (e.type === 'compressor_on' && e.timestamp <= trip) on = e;
  if (on && ev.some(e => e.type === 'compressor_off' && e.timestamp > on.timestamp && e.timestamp < trip)) on = null;
  const off = ev.find(e => e.type === 'compressor_off' && e.timestamp >= trip && e.timestamp <= trip + 600) || null;
  const nextSame = ev.find(e => e.type === 'error_appeared' && e.fault_code === fault.code && e.timestamp > trip + 1);
  const cleared = fault.cleared && fault.cleared >= trip && (!nextSame || fault.cleared <= nextSame.timestamp) ? fault.cleared : null;
  let restart = null;
  if (cleared && covered(trip)) {
    const r = ev.find(e => e.type === 'compressor_on' && e.timestamp > cleared);
    if (r && (!nextSame || r.timestamp < nextSame.timestamp)) restart = r;
  }
  const before = (samples || []).filter(s => s.t <= 0);
  const pick = k => { for (let i = before.length - 1; i >= 0; i--) if (before[i][k] != null) return before[i][k]; return null; };
  const pre = {};
  for (const k of Object.keys(LINES)) pre[k] = pick(k);
  // The aux (EVI) valve: the last move before the trip and its peak in the 5 minutes before.
  const aux = before.filter(s => s.t > -300 && s.eev2 != null);
  let auxT = null;
  for (let i = aux.length - 1; i > 0; i--) if (aux[i].eev2 !== aux[i - 1].eev2) { auxT = aux[i].t; break; }
  const peak = aux.length ? Math.max(...aux.map(s => s.eev2)) : null;
  const running = !!(on || (pre.hz != null && pre.hz > 0));
  return { on: on && covered(on.timestamp) ? on.timestamp : null, off: off ? off.timestamp : null, cleared,
    restart: restart ? restart.timestamp : null, pre, auxT, auxPeak: peak, running };
}
// The "What happened" text. fmt: { T(celsius), hm(unix), dur(seconds) }.
function summary(f, st, trip, fine, fmt) {
  const about = fine ? '' : 'about ';
  const out = [];
  const air = st.pre.air != null ? ` at ${fmt.T(st.pre.air)} outdoors` : '';
  if (st.running) {
    const into = st.on != null ? `, ${about}${fmt.dur(trip - st.on)} into a run` : '';
    out.push(`${f.code} stopped the heat pump at ${fmt.hm(trip)}${into}${air}.`);
  } else out.push(`${f.code} appeared at ${fmt.hm(trip)}${air}, while the compressor was off.`);
  if (st.auxT != null && st.auxPeak != null && st.pre.eev2 != null && st.auxPeak > st.pre.eev2) {
    out.push(`${fine ? fmt.dur(-st.auxT) : `About ${Math.max(1, Math.round(-st.auxT / 60))} min`} before, the aux (EVI) valve had closed from ${st.auxPeak} to ${st.pre.eev2} steps.`);
  }
  if (st.pre.suc != null && st.pre.dis != null) out.push(`At the trip, suction was ${fmt.T(st.pre.suc)} and discharge ${fmt.T(st.pre.dis)}.`);
  const tail = [];
  if (st.off != null) tail.push(`the compressor stopped ${fmt.dur(st.off - trip)} later`);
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

const api = { S8, WINDOWS, LINES, embedJson, embedScript, rowState, isTrigger, candidates, clockStepBetween, selectTrip, tripPosition,
  parseCapture, validEnvelope, decodeFrames, fresh, coverage, fineSamples, telemetrySamples, changedRegisters,
  regValue, story, summary };
if (typeof module === 'object' && module.exports) module.exports = api;
else root.FaultModel = api;
})(typeof globalThis !== 'undefined' ? globalThis : this);

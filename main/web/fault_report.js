// Fault report (#454). Runs inside the report page, after tschart and
// FaultModel, in the one script the page's CSP allows (its nonce). The data
// comes from the JSON block #fr-data and goes into the page through
// textContent and attributes only; nothing here fetches anything.
(() => {
'use strict';
const NONCE = (document.currentScript && document.currentScript.nonce) || '';
// The page as it arrived, for Save. Browsers hide nonces from the DOM, so put
// this script's back.
const SNAPSHOT = '<!doctype html>\n' + document.documentElement.outerHTML.replace('<script nonce="">', `<script nonce="${NONCE}">`);
// The chart library adds <style> elements; under the CSP they need the nonce.
const ce = Document.prototype.createElement;
document.createElement = function (tag, opts) {
  const el = ce.call(this, tag, opts);
  if (NONCE && String(tag).toLowerCase() === 'style') el.setAttribute('nonce', NONCE);
  return el;
};
const D = JSON.parse(document.getElementById('fr-data').textContent);
const FM = globalThis.FaultModel, M = D.meta, TRIP = M.trip, TZ = M.tzOff || 0;

// ---- DOM helpers: text only ----
const $ = id => document.getElementById(id);
function h(tag, attrs, ...kids) {
  const el = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v == null || v === false) continue;
    if (k === 'class') el.className = v;
    else if (k.startsWith('on')) el.addEventListener(k.slice(2), v);
    else el.setAttribute(k, v === true ? '' : String(v));
  }
  for (const k of kids.flat(Infinity)) if (k != null && k !== false) el.append(k instanceof Node ? k : String(k));
  return el;
}
const SVG = 'http://www.w3.org/2000/svg';
function sv(tag, attrs, parent) {
  const el = document.createElementNS(SVG, tag);
  for (const [k, v] of Object.entries(attrs || {})) el.setAttribute(k, String(v));
  if (parent) parent.appendChild(el);
  return el;
}

// ---- styles (the only <style>, nonce'd) ----
const css = document.createElement('style');
css.textContent = `
:root { --text:#1f2937; --dim:#6b7280; --line:#e5e7eb; --paper:#fff; --soft:#f8fafc;
  --danger:#dc2626; --warn:#d97706; --ok:#16a34a;
  --ts-text:var(--text); --ts-dim:var(--dim); --ts-grid:var(--line); --ts-panel:var(--paper); --ts-card:#fff; --ts-danger:var(--danger); }
* { box-sizing:border-box }
body { margin:0; background:#e5e7eb; font:13px/1.45 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif; color:var(--text) }
.page { width:1000px; max-width:100%; margin:20px auto; background:var(--paper); padding:36px 44px; box-shadow:0 1px 4px rgba(0,0,0,.12) }
h1 { font-size:22px; margin:0; line-height:1.25 } h2 { font-size:15px; margin:26px 0 10px; padding-bottom:6px; border-bottom:2px solid var(--text); break-after:avoid }
h2 .sub { font-weight:400; font-size:12px }
.sub { color:var(--dim) } .note { color:var(--dim); font-size:11px; margin-top:4px } .dim { color:var(--dim) }
.head { display:flex; justify-content:space-between; align-items:flex-start; gap:24px }
.head > div:first-child { min-width:0 }
.head .meta { display:grid; grid-template-columns:auto auto; gap:2px 14px; font-size:12px; flex:none }
.head .meta > span:nth-child(odd) { color:var(--dim) } .head .meta > span { white-space:nowrap }
.code-big { color:var(--danger) }
.cov { margin-top:10px; display:flex; flex-wrap:wrap; gap:4px 18px; font-size:12px; padding:8px 12px; background:var(--soft); border:1px solid var(--line); border-radius:6px }
.cov.warn { background:#fffbeb; border-color:#fde68a }
.cov a { color:#1d4ed8; font-weight:600 }
.verdict { margin-top:14px; font-size:14.5px; font-weight:500; padding:10px 14px; border-radius:6px; background:#fef2f2; border:1px solid #fecaca; line-height:1.5 }
.verdict .vh { font-size:11px; font-weight:700; text-transform:uppercase; letter-spacing:.05em; color:var(--danger); margin-bottom:2px }
.verdict .vs { font-size:12.5px; color:var(--dim); margin-top:4px; font-weight:400 }
.tiles { display:grid; grid-template-columns:repeat(4,1fr); gap:10px; margin-top:12px }
.tile { border:1px solid var(--line); border-radius:6px; padding:10px 12px; break-inside:avoid; min-width:0 }
.tile .l { color:var(--dim); font-size:11px; text-transform:uppercase; letter-spacing:.04em }
.tile .v { font-size:20px; font-weight:600; margin-top:2px; overflow-wrap:anywhere } .tile .s { color:var(--dim); font-size:11.5px }
.chart { break-inside:avoid } .chart.fine { height:640px } .chart.lead { height:360px }
#p2 > .keep:first-child > h2 { margin-top:0 }
table { width:100%; border-collapse:collapse; font-size:12px; font-variant-numeric:tabular-nums }
thead { display:table-header-group } tr { break-inside:avoid }
th { text-align:left; font-weight:600; color:var(--dim); border-bottom:1px solid var(--text); padding:5px 6px; white-space:nowrap }
td { border-bottom:1px solid var(--line); padding:4px 6px } td.n, th.n { text-align:right }
tr.flag td { background:#fff7ed; font-weight:600 }
tr.chg td { background:#fffbeb } tr.chg td.v { font-weight:600 }
td.det { color:var(--dim); font-size:11.5px }
.code { display:inline-block; min-width:30px; padding:0 4px; border:1px solid var(--line); border-radius:4px; background:var(--soft); font:600 10.5px/16px ui-monospace,Consolas,monospace; color:var(--dim); text-align:center }
td.reg, th.reg { font:600 11.5px ui-monospace,Consolas,monospace; width:84px; white-space:nowrap }
td.n, .ev td:first-child { white-space:nowrap }
.tag { display:inline-block; padding:0 6px; border-radius:9px; font-size:11px; background:var(--soft); border:1px solid var(--line) }
.tag.bad { color:var(--danger); border-color:#fecaca; background:#fef2f2 }
.demo { display:inline-block; margin-left:10px; padding:0 8px; border-radius:9px; font-size:11px; font-weight:700; background:#fef3c7; color:#92400e; border:1px solid #fde68a; white-space:nowrap }
th.sortable { cursor:pointer; user-select:none } th.sortable:hover, th.sortable.on { color:var(--text) }
th.sortable button { font:inherit; color:inherit; background:none; border:0; padding:0; cursor:pointer }
th.sp, td.sp { width:110px; text-align:center }
.spark { display:block; margin:0 auto; overflow:visible } .spark path { fill:none; stroke:#475569; stroke-width:1.2 } .spark .sp0 { stroke:var(--danger); stroke-width:1; stroke-dasharray:2 2 }
.rtools { display:flex; flex-wrap:wrap; align-items:center; gap:8px 16px; margin:0 0 8px }
.seg { display:inline-flex; border:1px solid var(--line); border-radius:6px; overflow:hidden }
.seg button { font:inherit; font-size:12px; border:0; border-left:1px solid var(--line); background:#fff; padding:4px 10px; cursor:pointer; color:var(--text) }
.seg button:first-child { border-left:0 } .seg button.on { background:var(--text); color:#fff }
.rtools .chk { display:inline-flex; align-items:center; gap:6px; font-size:12px; cursor:pointer }
.rtools input[type=search] { font:inherit; font-size:12px; padding:4px 8px; border:1px solid var(--line); border-radius:6px; min-width:180px; margin-left:auto }
.units { display:inline-flex; border:1px solid var(--line); border-radius:5px; overflow:hidden; width:max-content }
.units button { font:inherit; font-size:11px; border:0; background:#fff; padding:1px 8px; cursor:pointer; color:var(--dim) } .units button.on { background:var(--text); color:#fff }
.foot { margin-top:28px; color:var(--dim); font-size:11px; border-top:1px solid var(--line); padding-top:8px }
.empty { color:var(--dim); padding:8px 0; text-align:center }
.logo { padding-bottom:14px; margin-bottom:18px; border-bottom:1px solid var(--line); display:flex; align-items:center; justify-content:space-between; gap:12px }
.logo img { height:40px; display:block }
.save { font:inherit; font-size:13px; font-weight:600; padding:6px 14px; border-radius:6px; border:1px solid var(--line); background:#fff; color:var(--text); cursor:pointer }
.save:hover { background:var(--soft) }
.hint-touch { display:none }
@media (hover:none) { .hint-hover { display:none } .hint-touch { display:inline } }
@media (max-width:760px) {
  .page { padding:20px 16px; margin:0 } .head { flex-direction:column; gap:12px } .head .meta > span { white-space:normal }
  .tiles { grid-template-columns:repeat(2,1fr) } .chart.fine { height:600px }
  th.sp, td.sp { display:none } .rtools input[type=search] { margin-left:0; flex:1 }
  .regs th:nth-child(7), .regs td:nth-child(7) { display:none }
  .regs { display:block; overflow-x:auto } .regs td { white-space:nowrap } .regs td:nth-child(2) { white-space:normal; min-width:110px }
  .ev td.det { min-width:90px }
}
@media (pointer:coarse) { .save, .units button, .seg button { min-height:44px } }
.print-only { display:none }
@media print {
  @page { margin:12mm 10mm 14mm }
  body { background:#fff } .page { box-shadow:none; margin:0; width:auto; padding:0 }
  .brk { break-before:page } .keep { break-inside:avoid } .rtools, .screen-only, .save { display:none }
  .units { border:0 } .units button:not(.on) { display:none } .units button.on { background:none; color:inherit; padding:0 }
  .chart.fine { height:600px } .cov a { color:inherit }
  [data-tschart-chip] { pointer-events:none }
  .tschart-card, .tschart-cursor, .tschart-dot { display:none }
  /* Chrome leaves buttons blank in a table header repeated on later pages. */
  th.sortable button { display:none } .print-only { display:inline }
  /* Keep the register table inside the 190 mm text width. */
  .regs th { white-space:normal; vertical-align:bottom } .regs th, .regs td { padding-left:4px; padding-right:4px }
  th.sp, td.sp { width:76px } .spark { width:72px }
}
/* Set just before printing so the charts are drawn at the paper's width:
   190 mm fits A4 and Letter inside the @page margins. */
body.printing .page { width:190mm; max-width:190mm; padding:0; margin:0; box-shadow:none }
body.printing .chart.fine { height:600px }`;
document.head.appendChild(css);

// ---- units and formatting ----
const stored = (() => { try { return localStorage.getItem('reportUnit'); } catch (e) { return null; } })();
let F = (stored === 'C' || stored === 'F' ? stored : M.unitPref) === 'F';
const U = () => F ? '°F' : '°C';
const tc = c => F ? c * 1.8 + 32 : c;
const neg = s => String(s).replace(/^-/, '−');
const NB = '\u00a0';
const T0 = c => c == null ? '--' : neg(`${Math.round(tc(c))}${NB}${U()}`);
const pad = n => String(n).padStart(2, '0');
const parts = t => { const d = new Date((t + TZ) * 1000); return { h: d.getUTCHours(), m: d.getUTCMinutes(), s: d.getUTCSeconds(), d }; };
const h12 = h => `${h % 12 || 12}`;
const clockOf = (p, sec) => M.h24 ? `${pad(p.h)}:${pad(p.m)}${sec ? `:${pad(p.s)}` : ''}`
  : `${h12(p.h)}:${pad(p.m)}${sec ? `:${pad(p.s)}` : ''}${NB}${p.h < 12 ? 'AM' : 'PM'}`;
const clock = t => clockOf(parts(t), true);
const hm = t => clockOf(parts(t), false);
const dateLong = t => parts(t).d.toLocaleDateString('en-CA', { timeZone: 'UTC', weekday: 'short', month: 'short', day: 'numeric', year: 'numeric' });
const rel = s => { s = Math.round(s); return s === 0 ? '0:00' : `${s < 0 ? '−' : '+'}${Math.floor(Math.abs(s) / 60)}:${pad(Math.abs(s) % 60)}`; };
const dur = s => {
  s = Math.round(Math.abs(s));
  if (s >= 3600) { const hh = Math.floor(s / 3600), m = Math.round((s % 3600) / 60); return m ? `${hh}${NB}h ${m}${NB}min` : `${hh}${NB}h`; }
  const m = Math.floor(s / 60), r = s % 60;
  return m ? (r ? `${m}${NB}min ${r}${NB}s` : `${m}${NB}min`) : `${r}${NB}s`;
};
const isTemp = u => typeof u === 'string' && /^°?C$/.test(u.trim());

// ---- data ----
const fault = D.fault, code = M.code;
const cap = D.capture;
const dec = cap ? { frames: cap.frames, gaps: cap.gaps || [] } : null;
const cat = D.catalog;
const fine = dec ? FM.fineSamples(dec, cat, -310, 310) : null;
const tel = FM.telemetrySamples(D.telemetry, TRIP);
const evs = (D.events || []).slice().sort((a, b) => a.timestamp - b.timestamp);
// Compressor state at the trip needs a reading within 3 s (second-by-second)
// or 60 s (30-second history) of it.
const st = FM.story({ fault, trip: TRIP, events: evs, samples: fine || tel, eventsFrom: D.eventsFrom, maxAge: fine ? 3 : 60 });
// How long this trip stayed active: from its own clear (not one after a later
// recurrence), or until now while still active. Unknown -> no band.
const faultEnd = st.cleared != null ? st.cleared - TRIP : fault.active ? Math.max(2, M.generated - TRIP) : null;
// Later appearances of the same code, from the event log (markers only).
const repeats = evs.filter(e => e.type === 'error_appeared' && e.fault_code === code && Math.abs(e.timestamp - TRIP) > 1).map(e => e.timestamp - TRIP);
const pos = cap && cap.position;
const cov = cap && cap.coverage;
const charts = [];

function header() {
  const logo = h('div', { class: 'logo' },
    M.logo ? h('img', { src: M.logo, alt: 'Arctic Heat Pumps' }) : h('b', {}, 'Arctic Heat Pumps'),
    h('button', { class: 'save', type: 'button', onclick: save }, 'Save'));
  const unitBtn = u => h('button', { type: 'button', 'data-u': u, class: (F ? 'F' : 'C') === u ? 'on' : null, 'aria-pressed': String((F ? 'F' : 'C') === u),
    onclick: () => { F = u === 'F'; try { localStorage.setItem('reportUnit', u); } catch (e) { /* file:// */ } render(); } }, `°${u}`);
  const meta = h('div', { class: 'meta' },
    M.unit && M.unit !== M.host ? [h('span', {}, 'Heat pump'), h('span', {}, M.unit)] : null,
    h('span', {}, 'Controller'), h('span', {}, `${M.host} · ${M.fw}`),
    h('span', {}, 'Trip'), h('span', {}, `${clock(TRIP)} (${M.tzLabel})`),
    h('span', {}, 'Outdoor'), h('span', {}, T0(st.pre.air)),
    pos ? [h('span', {}, 'Repeat'), h('span', {}, `Trip ${pos.n} of ${pos.of}${pos.first ? ` since ${hm(pos.first)}` : ''}`)] : null,
    h('span', {}, 'Detail'), h('span', {}, cov ? `Every second, ${span()}` : '30-second history only'),
    h('span', {}, 'Units'), h('span', { class: 'units', role: 'group', 'aria-label': 'Temperature units' }, unitBtn('C'), unitBtn('F')));
  const title = h('h1', {}, 'Fault report: ', h('span', { class: 'code-big' }, code), ' ', M.label);
  const sub = h('div', { class: 'sub' }, `${M.unit} · ${dateLong(TRIP)}, ${clock(TRIP)}`, M.demo ? h('span', { class: 'demo' }, 'Demo data') : null);
  return [logo, h('div', { class: 'head' }, h('div', {}, title, sub), meta)];
}
// What the second-by-second data actually covers, in words.
function span() {
  if (!cov) return '';
  if (cov.pre >= 299 && cov.post >= 299) return '5 minutes either side';
  return `${dur(cov.pre)} before to ${dur(cov.post)} after`;
}
function coverageLine() {
  const items = [];
  if (M.help) items.push(h('a', { href: M.help, target: '_blank', rel: 'noopener noreferrer' }, `Arctic troubleshooting guide for ${code} ↗`));
  if (cov) {
    let t = `Second-by-second data: ${dur(cov.pre)} before and ${dur(cov.post)} after the trip`;
    if (cov.gaps) t += `, ${cov.gaps} ${cov.gaps === 1 ? 'gap' : 'gaps'} over 3 s`;
    items.push(h('span', {}, t));
    if (cov.open) items.push(h('span', {}, 'Still recording when this report was made'));
    else if (cov.cut) items.push(h('span', {}, 'The download stopped early: part of the data is missing'));
    else if (cov.reason === 'preempted') items.push(h('span', {}, 'The controller ended this recording early'));
    if (cov.short && !cov.summary) items.push(h('span', {}, `This capture keeps ${dur(cov.want_post)} after a trip`));
    if (cov.summary) items.push(h('span', {}, 'Repeated trip: a shorter recording was kept'));
    items.push(h('span', { class: 'dim' }, `Raw data: History → Faults on ${M.host}, from a computer`));
  }
  return h('div', { class: `cov${cov && !cov.full ? ' warn' : ''}` }, items);
}
function verdict() {
  const fmt = { T: T0, hm, dur };
  const text = FM.summary(fault, st, TRIP, !!cap, fmt);
  const sub = pos ? h('div', { class: 'vs' }, `Trip ${pos.n} of ${pos.of}${pos.first ? ` since ${hm(pos.first)}` : ''}.`) : null;
  return h('div', { class: 'verdict' }, h('div', { class: 'vh' }, 'What happened'), text, sub);
}
function tiles() {
  const ap = cap ? '' : '≈ ';
  const tile = (l, v, s) => h('div', { class: 'tile' }, h('div', { class: 'l' }, l), h('div', { class: 'v' }, v), h('div', { class: 's' }, s));
  const p = st.pre;
  const runFor = st.on != null ? TRIP - st.on : null;
  const auxMove = st.auxT != null && st.auxPeak != null && p.eev2 != null ? `${st.auxPeak} → ${p.eev2}${NB}steps, last move ${cap ? rel(st.auxT) : `≈ ${rel(Math.round(st.auxT / 30) * 30)}`}` : '--';
  return h('div', { class: 'tiles' },
    tile('Ran before the trip', runFor != null ? ap + dur(runFor) : '--', st.on != null ? `Started ${clock(st.on)}`
      : st.running === true ? 'Start not in the event log' : st.running === false ? 'Compressor off' : 'Compressor state unknown'),
    tile('Suction at trip', p.suc != null ? ap + T0(p.suc) : '--', `Outdoor coil ${T0(p.coil)}`),
    tile('Discharge at trip', p.dis != null ? ap + T0(p.dis) : '--', p.hz != null ? `Compressor ${Math.round(p.hz)}${NB}Hz` : 'Compressor --'),
    tile('Aux EEV (EVI)', p.eev2 != null ? `${ap}${p.eev2}${NB}steps` : '--', auxMove));
}

// ---- charts ----
const relTick = t => t === 0 ? 'trip' : `${t < 0 ? '−' : '+'}${Math.abs(t) / 60} min`;
const fmtTemp = (v, ctx) => neg(ctx === 'axis' ? `${Math.round(v)}°` : `${Math.round(v)}${NB}${U()}`);
const fmtN = unit => (v, ctx) => neg(ctx === 'axis' ? `${Math.round(v)}` : `${Math.round(v)}${NB}${unit}`);
const COL = { suc: '#2563eb', dis: '#dc2626', coil: '#0891b2', air: '#334155', hz: '#7c3aed', fan: '#64748b', eev: '#ea580c', eev2: '#16a34a',
  inl: '#0ea5e9', outl: '#e11d48', amps: '#a16207', vdc: '#475569' };
function base(el) {
  const ch = new TsChart(el, { id: el.id, header: { chips: true, key: false, tagsButton: false }, input: { pan: false }, axis: 'outside',
    fineTicks: true, metrics: { paneGap: 18 }, timeFormat: relTick, utcOffset: () => 0 });
  ch.setEndTags(false);
  ch.addSource('s');
  charts.push(ch);
  return ch;
}
const card = (c, cd) => { cd.add('title', `${clock(TRIP + c.time)} · ${rel(c.time)}`); cd.addLayers(); };
const T = v => v == null ? null : tc(v);
function fineChart(el) {
  const ch = base(el);
  const pT = ch.addPane({ id: 't', weight: 3, color: 'var(--dim)', maxTicks: 4, fmt: fmtTemp, range: { auto: true, minSpan: 10 } });
  const L = (p, id, name, color, value, extra = {}) => ch.addLayer(p, { id, name, color, value, geom: 'line', width: 1.6, interp: 'plateau', ...extra });
  const S = { geom: 'step', interp: 'none' };
  L(pT, 'dis', 'Discharge (A1)', COL.dis, s => T(s.dis));
  L(pT, 'suc', 'Suction (A3)', COL.suc, s => T(s.suc));
  L(pT, 'coil', 'Outdoor coil (A2)', COL.coil, s => T(s.coil));
  L(pT, 'air', 'Outdoor (o4)', COL.air, s => T(s.air), { width: 1.2, dash: '4 3' });
  const pH = ch.addPane({ id: 'hz', weight: 1.4, color: COL.hz, maxTicks: 3, fmt: fmtN('Hz'), range: { auto: true, includeZero: true, minSpan: 20 } });
  L(pH, 'hz', 'Compressor (A14)', COL.hz, s => s.hz, S);
  const pF = ch.addPane({ id: 'fan', weight: 1, color: COL.fan, maxTicks: 2, fmt: fmtN('rpm'), range: { auto: true, includeZero: true, minSpan: 200 } });
  L(pF, 'fan', 'Fan (A10)', COL.fan, s => s.fan, S);
  const pV = ch.addPane({ id: 'eev', weight: 1.8, color: COL.eev, maxTicks: 3, fmt: fmtN('steps'), range: { auto: true, includeZero: true, minSpan: 100 } });
  L(pV, 'eev', 'Main EEV (A5)', COL.eev, s => s.eev, S);
  L(pV, 'eev2', 'Aux EEV (EVI, o6)', COL.eev2, s => s.eev2, S);
  const pW = ch.addPane({ id: 'w', weight: 1.4, color: 'var(--dim)', maxTicks: 3, fmt: fmtTemp, range: { auto: true, minSpan: 6 } });
  L(pW, 'outl', 'Leaving water (o3)', COL.outl, s => T(s.outl));
  L(pW, 'inl', 'Entering water (o2)', COL.inl, s => T(s.inl));
  const pA = ch.addPane({ id: 'a', weight: 1, color: COL.amps, maxTicks: 2, fmt: fmtN('A'), range: { auto: true, includeZero: true, minSpan: 10 } });
  L(pA, 'amps', 'Current (A4)', COL.amps, s => s.amps, S);
  const pD = ch.addPane({ id: 'v', weight: 1, color: COL.vdc, maxTicks: 2, fmt: fmtN('V'), range: { auto: true, minSpan: 40 } });
  L(pD, 'vdc', 'DC bus (A7)', COL.vdc, s => s.vdc, S);
  ch.addGroup({ id: 'g-t', label: 'Refrigerant temps', color: COL.dis, panes: [pT] });
  ch.addGroup({ id: 'g-c', label: 'Compressor & fan', color: COL.hz, panes: [pH, pF] });
  ch.addGroup({ id: 'g-v', label: 'Valves', color: COL.eev, panes: [pV] });
  ch.addGroup({ id: 'g-w', label: 'Water', color: COL.outl, panes: [pW] });
  ch.addGroup({ id: 'g-e', label: 'Electrical', color: COL.amps, panes: [pA, pD] });
  ch.addKey('fault', `${code} active`, 'var(--danger)', 'hatch');
  ch.setCard(card);
  // The axis spans what the capture covers (at least 30 s each side, at most 5 min).
  const lo = -Math.min(300, Math.max(30, cov.pre)), hi = Math.min(300, Math.max(30, cov.post));
  ch.setDataset({ requestId: 0, start: lo, end: hi, sources: { s: { samples: fine, time: 't', gap: 3 } }, applied: () => {
    ch.setSpans(0, faultEnd == null ? [] : [{ start: 0, end: Math.max(2, Math.min(faultEnd, hi)), minWidth: 2, key: 'fault' }]);
    ch.setNotes([{ time: 0, text: code, color: 'var(--danger)' }].concat(repeats.filter(t => t > lo && t < hi).map(t => ({ time: t, text: code, color: 'var(--danger)' }))), '⚠ ');
    ch.setStatus('ok');
  } });
  ch.flush();
}
function leadChart(el, a, b) {
  const ch = base(el);
  const pT = ch.addPane({ id: 't', weight: 3, color: 'var(--dim)', maxTicks: 4, fmt: fmtTemp, range: { auto: true, minSpan: 10 } });
  const L = (p, id, name, color, value, extra = {}) => ch.addLayer(p, { id, name, color, value, geom: 'line', width: 1.5, ...extra });
  L(pT, 'outl', 'Leaving water', COL.outl, s => T(s.outl));
  L(pT, 'inl', 'Entering water', COL.inl, s => T(s.inl));
  L(pT, 'dis', 'Discharge', COL.dis, s => T(s.dis));
  L(pT, 'suc', 'Suction', COL.suc, s => T(s.suc));
  L(pT, 'air', 'Outdoor', COL.air, s => T(s.air), { width: 1.2, dash: '4 3' });
  const pH = ch.addPane({ id: 'hz', weight: 1.2, color: COL.hz, maxTicks: 3, fmt: fmtN('Hz'), range: { auto: true, includeZero: true, minSpan: 20 } });
  L(pH, 'hz', 'Compressor', COL.hz, s => s.hz, { geom: 'step' });
  const pV = ch.addPane({ id: 'eev', weight: 1.2, color: COL.eev, maxTicks: 3, fmt: fmtN('steps'), range: { auto: true, includeZero: true, minSpan: 100 } });
  L(pV, 'eev', 'Main EEV', COL.eev, s => s.eev, { geom: 'step' });
  L(pV, 'eev2', 'Aux EEV (EVI)', COL.eev2, s => s.eev2, { geom: 'step' });
  ch.addGroup({ id: 'g-t', label: 'Temperatures', color: COL.dis, panes: [pT] });
  ch.addGroup({ id: 'g-c', label: 'Compressor', color: COL.hz, panes: [pH] });
  ch.addGroup({ id: 'g-v', label: 'Valves', color: COL.eev, panes: [pV] });
  ch.addKey('fault', `${code} active`, 'var(--danger)', 'hatch');
  if (cap) ch.addKey('win', 'Second-by-second window', '#94a3b8', { style: 'fill', fillStrength: '18%' });
  ch.setCard(card);
  const samples = tel.filter(s => s.t >= a - 60 && s.t <= b + 60).map(s => s.conn ? s : { t: s.t });
  ch.setDataset({ requestId: 0, start: a, end: b, sources: { s: { samples, time: 't', gap: 90 } }, applied: () => {
    if (cov) ch.setSpans(0, [{ start: -cov.pre, end: Math.min(b, Math.max(1, cov.post)), minWidth: 2, key: 'win' }]);
    ch.setSpans(1, faultEnd == null ? [] : [{ start: 0, end: Math.min(b, Math.max(2, faultEnd)), minWidth: 2, key: 'fault' }]);
    const marks = [{ time: 0, text: el.clientWidth > 600 && repeats.some(t => t >= a && t <= b) ? `${code} (this trip)` : code, color: 'var(--danger)' }]
      .concat(repeats.filter(t => t >= a && t <= b).map(t => ({ time: t, text: code, color: 'var(--danger)' })));
    ch.setNotes(marks, '⚠ ');
    ch.setStatus('ok');
  } });
  ch.flush();
}
const hoverHint = () => h('span', { class: 'screen-only' }, h('span', { class: 'hint-hover' }, '; hover for values'), h('span', { class: 'hint-touch' }, '; tap the chart for values'));

// ---- events ----
function eventsTable() {
  const rows = evs.filter(e => Math.abs(e.timestamp - TRIP) <= 600);
  const head = h('h2', {}, 'Events, 10 minutes either side');
  const out = [head];
  if (D.eventsFrom != null && D.eventsFrom > TRIP - 600) out.push(h('div', { class: 'note' }, `Events before ${hm(D.eventsFrom)} are no longer in the log.`));
  if (!rows.length) { out.push(h('div', { class: 'empty' }, 'No events')); return out; }
  const body = rows.map(e => {
    const d = e.timestamp - TRIP;
    const isTrip = e.type === 'error_appeared' && e.fault_code === code && d >= -1 && d <= 1;
    const what = e.type === 'error_appeared' ? h('span', { class: 'tag bad' }, e.name || e.type) : (e.name || e.type);
    return h('tr', { class: isTrip ? 'flag' : null }, h('td', {}, clock(e.timestamp)), h('td', { class: 'n' }, rel(d)), h('td', {}, what),
      h('td', { class: 'det' }, `${e.detail || ''}${isTrip ? `${e.detail ? ' · ' : ''}this trip` : ''}`));
  });
  out.push(h('table', { class: 'ev' }, h('thead', {}, h('tr', {}, h('th', {}, 'Time'), h('th', { class: 'n' }, 'From trip'), h('th', {}, 'Event'), h('th', {}, 'Detail'))),
    h('tbody', {}, body)));
  return out;
}

// ---- registers that changed ----
let regState = { filter: 'all', near: false, sort: 'addr', dir: 1, q: '' };
function regText(r, raw) {
  if (raw == null) return '--';
  if (r.isBit) return raw ? 'on' : 'off';
  if (!r.name) return String(raw);
  const v = FM.regValue(r, raw);
  if (isTemp(r.unit)) return T0(v);
  const n = Math.round(v * 100) / 100;
  return neg(`${n}${r.unit ? `${NB}${r.unit}` : ''}`);
}
function spark(r) {
  const s = r.series, w = 96, hh = 18;
  const svg = sv('svg', { class: 'spark', viewBox: `0 0 ${w} ${hh}`, width: w, height: hh, 'aria-hidden': 'true' });
  sv('line', { x1: w / 2, x2: w / 2, y1: 0, y2: hh, class: 'sp0' }, svg);
  const vals = s.map(p => FM.regValue(r, p[1]));
  const lo = Math.min(...vals), hi = Math.max(...vals), span = hi - lo || 1;
  let d = '';
  s.forEach((p, k) => {
    const x = (Math.max(-300, Math.min(300, p[0])) + 300) / 600 * w, y = hh - 1 - (vals[k] - lo) / span * (hh - 2);
    d += `${d ? 'L' : 'M'}${x.toFixed(1)},${y.toFixed(1)}`;
  });
  sv('path', { d }, svg);
  return svg;
}
// One notation for a register or one of its bits: "@36" or "@36 bit 2".
const regRef = r => `@${r.addr}${r.bit != null ? `${NB}bit${NB}${r.bit}` : ''}`;
function regsSection() {
  const res = FM.changedRegisters(dec, cat, -300, 300);
  const rows = res.rows;
  const named = rows.filter(r => r.name).length;
  const wrap = h('div', { id: 'regs' });
  const tbody = h('tbody');
  const thead = h('thead');
  const seg = h('span', { class: 'seg', role: 'group', 'aria-label': 'Show' });
  const draw = () => {
    let list = rows.filter(r => regState.filter === 'all' || (regState.filter === 'named' ? r.name : !r.name));
    if (regState.near) list = list.filter(r => r.near != null && Math.abs(r.near) <= 30);
    if (regState.q) {
      const q = regState.q.toLowerCase();
      list = list.filter(r => `${regRef(r).replace(/\u00a0/g, ' ')} ${r.name || 'Undocumented'} ${r.code || ''}`.toLowerCase().includes(q));
    }
    const key = { addr: r => r.addr * 32 + (r.bit || 0), name: r => r.name || `~${String(r.addr).padStart(4, '0')}`, near: r => r.near == null ? 1e9 : Math.abs(r.near), changes: r => r.changes }[regState.sort];
    list.sort((a, b) => (key(a) > key(b) ? 1 : key(a) < key(b) ? -1 : 0) * regState.dir);
    seg.replaceChildren(...[['all', `All ${rows.length}`], ['named', `Named ${named}`], ['raw', `Undocumented ${rows.length - named}`]].map(([k, l]) =>
      h('button', { type: 'button', class: regState.filter === k ? 'on' : null, 'aria-pressed': String(regState.filter === k), onclick: () => { regState.filter = k; draw(); } }, l)));
    const th = (k, label, cls = '') => h('th', { class: `${cls} sortable${regState.sort === k ? ' on' : ''}`, 'aria-sort': regState.sort === k ? (regState.dir > 0 ? 'ascending' : 'descending') : 'none' },
      h('button', { type: 'button', onclick: () => { regState.dir = regState.sort === k ? -regState.dir : 1; regState.sort = k; draw(); } }, label + (regState.sort === k ? (regState.dir > 0 ? ' ▲' : ' ▼') : '')),
      h('span', { class: 'print-only', 'aria-hidden': 'true' }, label));
    thead.replaceChildren(h('tr', {}, th('addr', 'Reg', 'reg'), th('name', 'Name'), h('th', { class: 'n' }, '10 s before'), h('th', { class: 'n' }, 'At trip'),
      h('th', { class: 'n' }, '5 min after'), th('near', 'Change nearest trip', 'n'), th('changes', 'Changes', 'n'), h('th', { class: 'sp' }, '−5 min … +5 min')));
    tbody.replaceChildren(...(list.length ? list.map(r => h('tr', { class: r.before !== r.at || (r.near != null && Math.abs(r.near) <= 2) ? 'chg' : null },
      h('td', { class: 'reg' }, regRef(r)),
      h('td', {}, r.name ? [r.code ? [h('span', { class: 'code' }, r.code), ' '] : null, r.name] : h('span', { class: 'dim' }, 'Undocumented')),
      h('td', { class: 'n' }, regText(r, r.before)), h('td', { class: 'n v' }, regText(r, r.at)), h('td', { class: 'n' }, regText(r, r.after)),
      h('td', { class: 'n' }, r.near == null ? '--' : rel(r.near)), h('td', { class: 'n' }, String(r.changes)), h('td', { class: 'sp' }, spark(r))))
      : [h('tr', {}, h('td', { colspan: 8, class: 'empty' }, 'No registers match.'))]));
  };
  const near = h('input', { type: 'checkbox', id: 'rnear', checked: regState.near, onchange: e => { regState.near = e.target.checked; draw(); } });
  const q = h('input', { type: 'search', id: 'rq', placeholder: 'Find register or name', 'aria-label': 'Find register or name', value: regState.q,
    oninput: e => { regState.q = e.target.value; draw(); } });
  wrap.append(h('div', { class: 'rtools' }, seg, h('label', { class: 'chk' }, near, ' Changed within 30 s of the trip'), q),
    h('table', { class: 'regs' }, thead, tbody),
    h('div', { class: 'note' }, `${res.unchanged} other registers held the same value for the whole capture. Undocumented registers show the raw value; their meaning isn't known yet. Highlighted rows changed at the trip.`));
  draw();
  return [h('h2', { class: 'regs-h' }, 'Registers that changed ', h('span', { class: 'sub' }, '— raw Macon registers in the capture window')), wrap];
}

// ---- page ----
function render() {
  for (const c of charts.splice(0)) { try { c.destroy(); } catch (e) { /* gone */ } }
  document.body.querySelectorAll('.page').forEach(p => p.remove());
  const p1 = h('div', { class: 'page', id: 'p1' }), p2 = h('div', { class: 'page brk', id: 'p2' });
  p1.append(...header(), verdict());
  if (!cap) p1.append(h('div', { class: 'cov warn' }, h('span', {}, h('b', {}, 'No second-by-second data for this trip.'),
    M.fallback ? ` The controller may have recorded it, but ${M.fallback}. The charts use the 30-second history.`
      : ' The controller didn\'t keep a recording that it can match to this fault. The charts use the 30-second history.')));
  p1.append(coverageLine(), tiles());
  let fineEl = null;
  if (cap) {
    fineEl = h('div', { id: 'fine', class: 'chart fine' });
    p1.append(h('div', { class: 'keep' }, h('h2', {}, `Second by second, ${span()} `, h('span', { class: 'sub' }, '— 1 sample per second from the fault capture', hoverHint())),
      fineEl, h('div', { class: 'note' }, `“trip” on the time axis is the moment ${code} appeared. `
        + (faultEnd != null ? `The shaded band is while ${code} was active. ` : `How long ${code} stayed active isn't known. `)
        + 'Gaps in a line mean the controller missed a reading.')));
  }
  const [a, b] = cap ? [-1800, 300] : [-1800, 600];
  const leadEl = h('div', { id: 'lead', class: 'chart lead' });
  p2.append(h('div', { class: 'keep' }, h('h2', {}, cap ? 'The 30 minutes before ' : 'Around the trip ',
    h('span', { class: 'sub' }, cap ? '— 30-second history, to 5 min after; the grey band is the second-by-second data above' : '— 30-second history, 30 min before to 10 min after', cap ? null : hoverHint())), leadEl));
  p2.append(...eventsTable());
  if (cap) p2.append(...regsSection());
  p2.append(h('div', { class: 'foot' }, `${M.unit} · Arctic Controller ${M.fw} · generated ${dateLong(M.generated)}, ${hm(M.generated)} · Temperatures in ${U()}; times are controller time (${M.tzLabel}).`));
  document.body.append(p1, p2);
  if (fineEl) fineChart(fineEl);
  leadChart(leadEl, a, b);
}
function save() {
  const a = document.createElement('a');
  a.href = URL.createObjectURL(new Blob([SNAPSHOT], { type: 'text/html' }));
  a.download = M.file || 'fault-report.html';
  document.body.appendChild(a); a.click(); a.remove();
  setTimeout(() => URL.revokeObjectURL(a.href), 10000);
}
const redraw = () => charts.forEach(c => { try { c.flush(); } catch (e) { /* ignore */ } });
// Printing: the second-by-second chart as tall as page 1 allows, up to 600 px
// and at least 420 px (Letter's printable height is the smaller, ~958 CSS px);
// otherwise it starts page 2.
const PRINT_H = 948;
window.addEventListener('beforeprint', () => {
  document.body.classList.add('printing');
  const el = $('fine');
  if (el) {
    const top = el.getBoundingClientRect().top + scrollY, note = el.nextElementSibling ? el.nextElementSibling.offsetHeight + 6 : 0;
    const room = Math.floor(PRINT_H - top - note), fits = room >= 420;
    // Too little room under the tiles: the chart starts page 2 at full height
    // and the 30-minute chart follows it on the same page.
    el.style.height = `${fits ? Math.min(600, room) : 600}px`;
    el.parentNode.classList.toggle('brk', !fits);
    $('p2').classList.toggle('brk', fits);
  }
  redraw();
});
window.addEventListener('afterprint', () => {
  document.body.classList.remove('printing');
  const el = $('fine');
  if (el) { el.style.height = ''; el.parentNode.classList.remove('brk'); $('p2').classList.add('brk'); }
  redraw();
});
render();
})();

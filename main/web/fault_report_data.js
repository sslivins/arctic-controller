    // ---- Fault report (#454): History -> Faults, one report per fault ----
    // The dashboard gathers the data (capture list and download, 30-second
    // history, events) and opens the report as its own tab: a blob document
    // holding the chart library, FaultModel and fault_report.js, under a CSP
    // that lets only its own nonce'd script run and blocks every request.
    const FR = { list: null, listAt: 0, listLoading: null, keys: "", earliest: undefined, earliestLoading: false,
      busy: null, jobs: {}, matched: {}, raw: {}, urls: [] };
    const FR_PAGE = 64, FR_PAGES = 4;
    // Limits (ms). Tests may shorten them through window.__frTest.
    const FR_LIMITS = { report: 120000, download: 90000, chunk: 30000, poll: 30000 };
    const frLim = k => (window.__frTest && window.__frTest[k]) || FR_LIMITS[k];
    const FR_STEPS = { fine: "reading second-by-second data", tel: "reading 30-second history", events: "reading events", save: "saving" };
    // Why a report fell back to the 30-second history (shown in the row).
    const FR_CAUSE = {
      busy: "the controller was busy",
      download: "the second-by-second download didn't finish",
      unavailable: "second-by-second data isn't available on this controller",
      ambiguous: "more than one recording could hold this fault",
      many: "too many recordings could hold this fault",
      clock: "the controller's clock may have changed since the recording started",
      unreadable: "the recording couldn't be read",
      gone: "the recording couldn't be found on the controller",
      unusable: "the recording has no readings from the time of the fault"
    };
    // Causes that leave the answer open (may go away on a second try, or
    // nothing was actually checked): the row keeps its neutral label.
    const FR_TRANSIENT = new Set(["busy", "download", "gone"]);
    const frKey = f => `${f.code}@${f.occurred}`;
    const frFaults = () => (state.errors.active || []).concat((state.errors.history || []).filter(f => !f.active));
    const frFault = key => frFaults().find(f => frKey(f) === key);
    window.addEventListener("pagehide", () => FR.urls.forEach(u => URL.revokeObjectURL(u)));

    // The capture list, every page (at most 256 captures). With a report job J
    // the pages are read within the report's deadline and, if the report gives
    // up part-way, nothing is published: a half-read list would look like
    // captures had disappeared.
    async function frLoadList(force = false, J = null) {
      if (FR.listLoading && !J) return FR.listLoading;
      if (!force && FR.list && Date.now() - FR.listAt < 60000) return FR.list;
      const get = url => J ? (frLeft(J), frGet(url, J)) : api(url);
      const load = (async () => {
        try {
          let page = await get(`/api/heatpump/fault-captures?offset=0&limit=${FR_PAGE}`);
          const list = { ...page, captures: [...(page.captures || [])] };
          for (let n = 1; n < FR_PAGES && list.captures.length < (page.total || 0) && (page.captures || []).length; n++) {
            page = await get(`/api/heatpump/fault-captures?offset=${list.captures.length}&limit=${FR_PAGE}`);
            list.captures.push(...(page.captures || []));
          }
          if (J) frLeft(J);
          FR.list = list;
          frPrune();
        } catch (e) {
          if (J && (e.deadline || J.dead)) throw frErr("deadline", { deadline: true });
          if (!FR.list) FR.list = { available: false, captures: [] };
        }
        finally { FR.listAt = Date.now(); if (FR.listLoading === load) FR.listLoading = null; }
        return FR.list;
      })();
      if (!J) FR.listLoading = load;
      return load;
    }
    // A new list: forget what reports found for faults that are gone, or whose
    // candidate files changed since (a capture that closed, gained a marker or
    // was replaced, or a new competitor: any of these can change the answer).
    function frPrune() {
      const caps = FR.list?.captures || [];
      const faults = new Map(frFaults().map(f => [frKey(f), f]));
      for (const [k, m] of Object.entries(FR.matched)) {
        const f = faults.get(k);
        if (!f || m.sig !== FaultModel.candidateSig(f, caps)) delete FR.matched[k];
      }
      for (const id of Object.keys(FR.raw)) {
        const c = caps.find(x => x.id === Number(id));
        if (!c || FR.raw[id].fp !== FaultModel.captureFp(c)) delete FR.raw[id];
      }
    }
    // Raw bytes are kept only for a closed file, tagged with its list state:
    // the prefix of an open file is not the recording, and a file that has
    // changed since is not the one these bytes came from.
    function frKeepRaw(c, cap, text) {
      if (c && !c.open && !cap?.header?.open) FR.raw[c.id] = { fp: FaultModel.captureFp(c), text };
    }
    function frCachedRaw(id) {
      const c = FR.list?.captures?.find(x => x.id === Number(id)), hit = FR.raw[id];
      return c && hit && hit.fp === FaultModel.captureFp(c) ? hit.text : null;
    }
    // History retention: the 30-second history's `earliest`. Unknown -> undefined.
    function frEarliest() {
      const e = state.tempHistory.data?.earliest;
      return e != null ? e : FR.earliest;
    }
    async function frLoadEarliest() {
      if (frEarliest() != null || FR.earliestLoading) return;
      FR.earliestLoading = true;
      try { FR.earliest = (await api("/api/heatpump/temperature-history?window=3600")).earliest; }
      catch { /* unknown: the buttons stay */ }
      finally { FR.earliestLoading = false; }
    }
    const frRowState = f => FaultModel.rowState(f, { earliest: frEarliest(), list: FR.list, matched: FR.matched[frKey(f)] || null });
    // Called on entering the Faults page and from the 5 s poll. The list is read
    // when the page opens, then again every 30 s while any capture is open, a
    // fault is active, or the set of faults has changed since the last read (a
    // fault that came and went while the page was showing).
    async function frRefresh(entering = false) {
      if (state.route !== "faults") return;
      const keys = frFaults().map(frKey).sort().join("|");
      const age = Date.now() - FR.listAt;
      const watch = !!FR.list?.captures?.some(c => c.open) || !!(state.errors.active || []).length || keys !== FR.keys;
      const due = !FR.list || (entering && age > 60000) || (watch && age >= frLim("poll"));
      const sig = () => JSON.stringify([frEarliest(), FR.list?.captures?.map(c => [c.id, c.open, c.complete])]);
      const before = sig();
      if (due) FR.keys = keys;
      await Promise.all([frLoadEarliest(), due ? frLoadList(true) : null]);
      if (state.route === "faults" && sig() !== before) render();
    }
    // The open capture whose trigger is this fault (R4), if any.
    function frPendingCapture(f) {
      if (!FR.list?.available || !f.occurred) return null;
      const m = FaultModel.candidates(f, FR.list.captures);
      return m.trigger && m.trigger.open ? m.trigger : null;
    }
    function frReadyText(cap) {
      const at = cap.trip_unix + (cap.post_s || 300);
      if (nowEpoch() < at) return `Fault report ready at about ${faultClock(at)}, once the 5 minutes after the fault are recorded`;
      return "Fault report not ready yet: the controller is still recording. It will appear here when the recording ends.";
    }

    // ---- the row ----
    const FR_ICON = `<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M6 2h8l6 6v14H6V2Zm7 1.5V9h5.5L13 3.5ZM8.5 12v1.5h9V12h-9Zm0 3.5V17h9v-1.5h-9Zm0 3.5v1.5h6V19h-6Z"/></svg>`;
    const FR_LABEL = { fine: "Second-by-second data", maybe: "May include second-by-second data", coarse: "30-second history only" };
    function frActions(f) {
      const key = frKey(f), job = FR.jobs[key], st = frRowState(f);
      if (st.kind === "no_time") return `<span class="f-old">No report: the time of this fault isn't known</span>`;
      if (st.kind === "expired") return `<span class="f-old">No report: history from then is no longer kept</span>`;
      if (st.kind === "pending") return `<span class="rep-note">${esc(frReadyText(st.capture))}</span>`;
      if (job && job.phase === "wait") {
        return `<span class="rep-busy" role="status" aria-live="polite">Controller busy. Trying again in ${job.wait}\u00a0s…</span>`;
      }
      if (job && job.phase === "run") {
        const what = job.raw ? "Downloading raw data" : "Generating report";
        return `<span class="rep-busy" role="status" aria-live="polite"><span class="spinner-inline" aria-hidden="true"></span>${what}${job.step ? `<span class="step">· ${esc(job.step)}</span>` : ""}</span>`;
      }
      const blocked = state.unreachable ? "The controller isn't responding" : FR.busy ? "Wait for the other report to finish" : "";
      // No label until the capture list has been read: a guess would be wrong half the time.
      const data = FR.list ? st.data : null;
      const note = data ? `<span class="rep-note${data === "fine" ? "" : " " + data}"><span class="dl" aria-hidden="true"></span>${FR_LABEL[data]}</span>` : "";
      const rawId = data === "fine" ? FR.matched[key]?.id || st.capture?.id : null;
      const raw = rawId ? `<button class="link-btn raw-link" data-action="fault-raw" data-key="${esc(key)}" data-id="${rawId}" ${blocked ? `disabled title="${esc(blocked)}"` : ""}>Raw data (JSON)</button>` : "";
      return `<button class="link-btn rep-btn" data-action="fault-report" data-key="${esc(key)}" ${blocked ? `disabled title="${esc(blocked)}"` : ""}>${FR_ICON}Fault report</button><span class="rep-meta">${note}${raw}</span>`;
    }
    function frMessage(f) {
      const key = frKey(f), job = FR.jobs[key];
      if (!job || job.phase === "run" || job.phase === "wait") return `<div class="f-msg"></div>`;
      const dis = FR.busy ? "disabled" : "";
      const again = `<button class="link-btn" data-action="fault-report" data-key="${esc(key)}" ${dis}>Try again</button>`;
      const dismiss = `<button class="link-btn f-dismiss" data-action="fault-dismiss" data-key="${esc(key)}">Dismiss</button>`;
      if (job.phase === "partial") {
        return `<div class="f-msg warn" role="alert"><span>Report opened, but part of the second-by-second data is missing${job.preempted ? " because the controller was busy" : ""}.</span>${again}${dismiss}</div>`;
      }
      if (job.phase === "fallback") {
        return `<div class="f-msg warn" role="alert"><span>Report opened with 30-second history only: ${esc(FR_CAUSE[job.cause] || FR_CAUSE.unreadable)}.</span>${again}${dismiss}</div>`;
      }
      if (job.phase === "raw") return `<div class="f-msg bad" role="alert"><span>${esc(job.msg)}</span><button class="link-btn" data-action="fault-raw" data-key="${esc(key)}" data-id="${job.id}" ${dis}>Try again</button>${dismiss}</div>`;
      return `<div class="f-msg bad" role="alert"><span>${esc(job.msg)}</span>${again}${dismiss}</div>`;
    }
    // Repaints the Faults page (row state lives in FR, so a re-render keeps it).
    function frPaint() { if (state.route === "faults") render(); }

    // ---- requests: bounded (R6) ----
    // Every report has one deadline, 120 s from the click; each request
    // gets at most what is left of it. A 503 with Retry-After is retried at most
    // 3 times with a countdown in the row; a 503 without it is final.
    class FrError extends Error {}
    const frErr = (msg, props) => Object.assign(new FrError(msg), props);
    function frLeft(J) {
      const left = J.until - Date.now();
      if (J.dead || left <= 0) throw frErr("deadline", { deadline: true });
      return left;
    }
    const frGet = (url, J) => api(url, { timeout: API_TIMEOUT_MS, until: J.until, alive: () => !J.dead });
    const frWords = e => e?.deadline ? "the controller took too long"
      : e?.busy ? "the controller is busy. Try again in a minute"
      : e?.unavailable ? "the controller couldn't provide the data"
      : e?.status === 404 ? "it is no longer on the controller"
      : e?.cut ? "the download didn't finish"
      : e?.unreachable || e?.timeout || !e?.status ? "the controller stopped answering" : "something went wrong on the controller";
    async function frRetry(fn, J) {
      for (let attempt = 0; ; attempt++) {
        frLeft(J);
        try { return await fn(); }
        catch (e) {
          if (e.status !== 503 || e.unavailable) throw e;
          if (!(e.retryAfter > 0)) { e.unavailable = true; throw e; }
          const wait = Math.min(30, e.retryAfter);
          if (attempt >= 3 || Date.now() + wait * 1000 >= J.until) throw frErr("busy", { busy: true });
          const prev = FR.jobs[J.key];
          for (let s = wait; s > 0; s--) {
            FR.jobs[J.key] = { ...prev, phase: "wait", wait: s }; frPaint();
            await new Promise(r => setTimeout(r, 1000));
            frLeft(J);
          }
          FR.jobs[J.key] = { ...prev, phase: "run" }; frPaint();
        }
      }
    }
    // A capture download, streamed, within the download limit overall (and what
    // is left of the report's deadline) and the chunk limit between chunks. A body cut
    // off keeps what arrived; the model salvages the whole frames before the cut.
    async function frDownload(id, J) {
      const ctl = new AbortController();
      let why = null;
      const hard = setTimeout(() => { why = "timeout"; ctl.abort(); }, Math.min(frLim("download"), frLeft(J)));
      let idle = null;
      const arm = () => { clearTimeout(idle); idle = setTimeout(() => { why = why || "stalled"; ctl.abort(); }, frLim("chunk")); };
      const done = () => { clearTimeout(hard); clearTimeout(idle); };
      arm();
      let res;
      try { res = await fetch(`/api/heatpump/fault-captures/${id}`, { signal: ctl.signal }); }
      catch { done(); throw frErr("unreachable", why ? { timeout: true, unreachable: true } : { unreachable: true }); }
      if (!res.ok) {
        done();
        const e = frErr(`HTTP ${res.status}`, { status: res.status, retryAfter: parseInt(res.headers.get("retry-after") || "", 10) || 0 });
        if (res.status === 401) { state.auth.loggedIn = false; render(); }
        if (res.status === 503 && !e.retryAfter) e.unavailable = true;
        throw e;
      }
      const reader = res.body.getReader(), dec = new TextDecoder();
      let text = "", cut = false;
      try {
        for (;;) {
          const { done: end, value } = await reader.read();
          if (end) break;
          text += dec.decode(value, { stream: true });
          arm();
        }
      } catch { cut = true; }
      finally { done(); }
      return { text, cut, why: cut ? why || "interrupted" : null };
    }

    // ---- gathering the report ----
    async function frEvents(from, J) {
      const list = [];
      let offset = 0, total = Infinity, oldest = null;
      while (offset < total) {
        const r = await frRetry(() => frGet(`/api/events?offset=${offset}&limit=128`, J), J);
        const evs = r.events || [];
        total = r.total || 0; offset += evs.length;
        for (const e of evs) if (e.timestamp > 0) { list.push(e); oldest = oldest == null ? e.timestamp : Math.min(oldest, e.timestamp); }
        if (!evs.length || (oldest != null && oldest < from)) break;
      }
      list.sort((a, b) => a.timestamp - b.timestamp);
      // Covered from `from` when the log reaches past it or holds every event.
      return { list, from: offset >= total || (oldest != null && oldest < from) ? null : oldest };
    }
    // Finds and reads the fault's capture (R1, R5). Every candidate (the
    // trigger and up to 3 files in all) is read; a report uses the capture only
    // when exactly one holds the fault and every other one provably doesn't.
    // Returns { hit }, { none } (no capture holds it: 30-second report) or
    // { fallback: cause } (30-second report with a warning).
    async function frFine(f, J, events) {
      let list = await frLoadList(true, J);
      J.list = list;
      if (!list.available) return { none: true };
      for (let pass = 0; pass < 2; pass++) {
        J.list = list;
        const m = FaultModel.candidates(f, list.captures);
        if (m.ambiguous) return { fallback: "ambiguous" };
        const tries = (m.trigger ? [m.trigger] : []).concat(m.list);
        if (!tries.length) return { none: true };
        if (tries.length > 3) return { fallback: "many" };
        const hits = [], open = [];
        let stale = false;
        for (const c of tries) {
          let got;
          try { got = await frRetry(() => frDownload(c.id, J), J); }
          catch (e) {
            if (e.deadline) throw e;
            // Gone since the list was read: read the list again once. Still
            // listed after that, yet not found: it can't be read.
            if (e.status === 404) { if (pass) open.push("gone"); else stale = true; continue; }
            if (e.unavailable) return { fallback: "unavailable" };
            open.push(e.busy ? "busy" : "download");
            continue;
          }
          const parsed = FaultModel.parseCapture(got.text);
          if (!parsed) { open.push(got.cut ? "download" : "unreadable"); continue; }
          if (!FaultModel.validEnvelope(parsed.cap, c)) { stale = true; open.push("unreadable"); continue; }
          const cut = got.cut || parsed.cut;
          const sel = FaultModel.selectTrip(f, parsed.cap, events.list, cut);
          if (sel.none) {
            if (!sel.conclusive) {
              const preempted = parsed.cap.end?.reason === "preempted";
              open.push(sel.none === "not_found" || sel.none === "incomplete" ? (preempted ? "busy" : "download")
                : sel.none === "unsynced" ? "unreadable" : sel.none);
            }
            continue;
          }
          const whole = !cut && parsed.cap.end?.truncated === false;
          hits.push({ c, cap: parsed.cap, sel, cut: cut || !whole, text: whole ? got.text : null });
        }
        if (stale && !pass) { list = await frLoadList(true, J); continue; }
        if (hits.length > 1) return { fallback: "ambiguous" };
        if (open.length) return { fallback: open[0] };
        if (!hits.length) return { none: true };
        const h = hits[0], dec = FaultModel.decodeFrames(h.cap, h.sel);
        if (!FaultModel.usableAt(dec)) return { fallback: h.cut ? (h.cap.end?.reason === "preempted" ? "busy" : "download") : "unusable" };
        if (h.text) frKeepRaw(h.c, h.cap, h.text);
        return { hit: { ...h, dec, cfg: list.config || {} } };
      }
      return { fallback: "unreadable" };
    }
    async function frBuild(f, J) {
      const step = s => { frLeft(J); FR.jobs[J.key] = { phase: "run", step: FR_STEPS[s] }; frPaint(); };
      const trip = f.occurred;
      step("events");
      const events = await frEvents(trip - 1800, J);
      step("fine");
      const fine = await frFine(f, J, events);
      J.cause = fine.fallback || null;
      // What this row's report contains, for its label; it stands while the
      // fault's candidate files are unchanged (frPrune).
      const sig = FaultModel.candidateSig(f, (J.list || FR.list || {}).captures || []);
      if (fine.hit) FR.matched[J.key] = { id: fine.hit.c.id, data: "fine", sig };
      // Listed but not found, twice: nothing was checked, so say only "may include".
      else if (fine.fallback === "gone") FR.matched[J.key] = { id: null, data: "maybe", sig };
      else if (fine.fallback && FR_TRANSIENT.has(fine.fallback)) delete FR.matched[J.key];
      else FR.matched[J.key] = { id: null, data: "coarse", sig };
      step("tel");
      const hist = await frRetry(() => frGet(`/api/heatpump/temperature-history?window=3600&end=${Math.min(trip + 600, nowEpoch())}`, J), J);
      if (!state.regCatalog) {
        try { const c = await frGet("/api/heatpump/catalog", J); state.regCatalog = { registers: c.registers, bits: c.bits, windows: c.windows }; }
        catch (e) { if (e.deadline) throw e; /* the register table then lists addresses only */ }
      }
      step("save");
      return frData(f, fine, hist, events);
    }
    function frData(f, fine, hist, events) {
      const trip = f.occurred, off = ctlOffset(trip), info = state.info || {}, prefs = state.preferences || {};
      const host = info.hostname || "arctic";
      const help = /^https?:\/\//.test(f.help_url || "") ? f.help_url : null;
      const now = nowEpoch();
      let capture = null;
      if (fine.hit) {
        const h = fine.hit, dec = h.dec;
        const summary = FR.list.captures.find(c => c.id === h.c.id) || h.c;
        capture = {
          id: h.c.id, frames: dec.frames.filter(x => x.t >= -310 && x.t <= 310).map(x => ({ ...x, regs: x.regs.slice(0, 108) })),
          gaps: dec.gaps.filter(g => g.end > -310 && g.start < 310), coverage: FaultModel.coverage(dec, h.cap, summary, h.sel, h.cfg),
          position: FaultModel.tripPosition(h.cap, h.sel, f.code),
          captured: (h.cap.header.episodes || []).find(e => e.code === f.code)?.captured || []
        };
      }
      const ev = events.list.filter(e => e.timestamp >= trip - 1800 && e.timestamp <= trip + 1800);
      return {
        meta: { unit: prefs.device_name || host, host, fw: info.version || "", code: f.code || "", label: f.name || f.description || "",
          help, trip, tzOff: off, tzLabel: fmtUtcOffset(off), demo: !!state.errors.demo_mode, generated: now,
          h24: !!use24h(), file: `${frSafe(host)}-fault-${frSafe(f.code)}-${frStamp(trip)}.html`,
          unitPref: prefs.temp_unit === "fahrenheit" ? "F" : "C", logo: frLogo(),
          fallback: fine.fallback ? FR_CAUSE[fine.fallback] || FR_CAUSE.unreadable : null },
        fault: { code: f.code, occurred: f.occurred, cleared: f.cleared || null, active: !!f.active },
        capture, catalog: state.regCatalog || null,
        telemetry: (hist.samples || []).filter(s => s.t >= trip - 1830 && s.t <= Math.min(trip + 630, now)),
        eventsFrom: events.from,
        events: ev.map(e => ({ timestamp: e.timestamp, type: e.type, fault_code: e.fault_code || null, name: eventName(e), detail: eventDetail(e) }))
      };
    }
    // The Arctic logo from the activity report, as an image the report's CSP allows.
    function frLogo() {
      const m = /const LOGO = '([^']+)'/.exec(document.getElementById("report-src").textContent);
      return m ? `data:image/svg+xml;charset=utf-8,${encodeURIComponent(m[1])}` : "";
    }
    function frNonce() {
      const b = crypto.getRandomValues(new Uint8Array(16));
      return btoa(String.fromCharCode(...b));
    }
    const FR_CSP = n => `default-src 'none'; script-src 'nonce-${n}'; style-src 'nonce-${n}'; img-src data: blob:; connect-src 'none'; form-action 'none'; base-uri 'none'; frame-src 'none'`;
    function frTitle(d) { return `Fault report: (${d.meta.code}) ${d.meta.label} · ${d.meta.host}`; }
    // The report page. DATA goes in a JSON block with <, >, & and the two line
    // separators escaped, so nothing in it can end the element.
    function frHtml(data) {
      const n = frNonce();
      const json = FaultModel.embedJson(data);
      const src = ["tschart-src", "fault-model-src", "fault-report-src"].map(id => document.getElementById(id).textContent).join("\n;\n");
      const close = "<" + "/script>";
      return `<!doctype html><html lang="en"><head><meta http-equiv="Content-Security-Policy" content="${FR_CSP(n)}"><meta charset="utf-8">`
        + `<meta name="referrer" content="no-referrer"><meta name="viewport" content="width=device-width, initial-scale=1"><title>${esc(frTitle(data))}</title></head>`
        + `<body><script type="application/json" id="fr-data">${json}${close}<script nonce="${n}">${FaultModel.embedScript(src)}${close}</body></html>`;
    }
    const frStamp = t => { const p = ctlParts(t), z = v => String(v).padStart(2, "0"); return `${p.y}${z(p.mo + 1)}${z(p.d)}-${z(p.h)}${z(p.mi)}${z(p.s)}`; };
    const frSafe = s => String(s || "arctic").replace(/[^\w.-]+/g, "-");
    function frSaveAs(blob, name) {
      const a = document.createElement("a");
      a.href = URL.createObjectURL(blob); a.download = name;
      document.body.appendChild(a); a.click(); a.remove();
      setTimeout(() => URL.revokeObjectURL(a.href), 10000);
    }
    const FR_PLACEHOLDER = `<!doctype html><html><head><meta charset="utf-8"><title>Generating report…</title></head>`
      + `<body style="margin:0;background:#e5e7eb;color:#6b7280;font:14px system-ui,sans-serif"><p style="padding:24px">Generating report…</p></body></html>`;

    async function frGenerate(key) {
      const f = frFault(key);
      if (!f || FR.busy || state.unreachable) return;
      // Open the tab inside the click, or the browser blocks it.
      let w = null;
      try { w = window.open("", "_blank"); } catch { w = null; }
      if (w) { try { w.opener = null; w.document.write(FR_PLACEHOLDER); w.document.close(); } catch { /* still usable */ } }
      const J = { key, until: Date.now() + frLim("report"), dead: false };
      FR.busy = key;
      FR.jobs[key] = { phase: "run", step: FR_STEPS.events };
      frPaint();
      let timer = null;
      try {
        // The whole report is bounded, even if a request ignores its own limit.
        const cap = new Promise((_, reject) => { timer = setTimeout(() => { J.dead = true; reject(frErr("deadline", { deadline: true })); }, frLim("report")); });
        const data = await Promise.race([frBuild(f, J), cap]);
        const blob = new Blob([frHtml(data)], { type: "text/html" });
        const name = data.meta.file;
        if (w && !w.closed) {
          const url = URL.createObjectURL(blob);
          FR.urls.push(url);
          w.location.replace(url);
        } else { frSaveAs(blob, name); toast("Fault report downloaded", "good", { detail: name }); }
        const cov = data.capture?.coverage;
        if (J.cause) FR.jobs[key] = { phase: "fallback", cause: J.cause };
        else if (cov && !cov.full && (cov.cut || cov.reason)) FR.jobs[key] = { phase: "partial", preempted: cov.reason === "preempted" };
        else FR.jobs[key] = null;
      } catch (e) {
        J.dead = true;
        if (w && !w.closed) w.close();
        FR.jobs[key] = { phase: "fail", msg: `Couldn't generate the report: ${frWords(e)}.` };
      } finally {
        clearTimeout(timer);
        FR.busy = null;
        frPaint();
      }
    }
    // Raw data download from the row, reusing a whole body a report already
    // read. Only a complete download is saved: it must parse as JSON and end
    // with end.truncated === false.
    async function frRaw(key, id) {
      if (FR.busy) return;
      const J = { key, until: Date.now() + frLim("report"), dead: false };
      FR.busy = key;
      FR.jobs[key] = { phase: "run", raw: true };
      frPaint();
      try {
        let text = frCachedRaw(id);
        if (!text) {
          const got = await frRetry(() => frDownload(id, J), J);
          let body = null;
          try { body = JSON.parse(got.text); } catch { body = null; }
          if (got.cut || !body || !body.end) throw frErr("cut", got.why === "timeout" ? { deadline: true } : { cut: true });
          if (body.end.truncated !== false) throw frErr("cut", body.end.reason === "preempted" ? { busy: true } : { cut: true });
          text = got.text;
          frKeepRaw(FR.list?.captures?.find(x => x.id === Number(id)), body, text);
        }
        frSaveAs(new Blob([text], { type: "application/json" }), `${frSafe(state.info?.hostname)}-fault-capture-${id}.json`);
        toast("Raw data downloaded", "good");
        FR.jobs[key] = null;
      } catch (e) {
        FR.jobs[key] = { phase: "raw", id, msg: `Couldn't download the raw data: ${frWords(e).replace(". Try again in a minute", "")}.` };
      } finally {
        if (FR.busy === key) FR.busy = null;
        frPaint();
      }
    }

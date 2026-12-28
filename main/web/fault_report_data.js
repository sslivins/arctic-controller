    // ---- Fault report (#454): History -> Faults, one report per past fault ----
    // The dashboard gathers the data (capture list and download, 30-second
    // history, events) and opens the report as its own tab: a blob document
    // holding the chart library, FaultModel and fault_report.js, under a CSP
    // that lets only its own nonce'd script run and blocks every request.
    const FR = { list: null, listAt: 0, listLoading: null, earliest: undefined, earliestLoading: false,
      busy: null, jobs: {}, matched: {}, raw: {}, urls: [], pollAt: 0 };
    const FR_PAGE = 64, FR_PAGES = 4;
    const FR_STEPS = { fine: "reading second-by-second data", tel: "reading 30-second history", events: "reading events", save: "saving" };
    const frKey = f => `${f.code}@${f.occurred}`;
    const frFault = key => (state.errors.history || []).find(f => !f.active && frKey(f) === key);
    window.addEventListener("pagehide", () => FR.urls.forEach(u => URL.revokeObjectURL(u)));

    // The capture list, every page (at most 256 captures).
    async function frLoadList(force = false) {
      if (FR.listLoading) return FR.listLoading;
      if (!force && FR.list && Date.now() - FR.listAt < 60000) return FR.list;
      FR.listLoading = (async () => {
        try {
          let page = await api(`/api/heatpump/fault-captures?offset=0&limit=${FR_PAGE}`);
          const list = { ...page, captures: [...(page.captures || [])] };
          for (let n = 1; n < FR_PAGES && list.captures.length < (page.total || 0) && (page.captures || []).length; n++) {
            page = await api(`/api/heatpump/fault-captures?offset=${list.captures.length}&limit=${FR_PAGE}`);
            list.captures.push(...(page.captures || []));
          }
          FR.list = list; FR.listAt = Date.now();
        } catch { if (!FR.list) FR.list = { available: false, captures: [] }; }
        finally { FR.listLoading = null; }
        return FR.list;
      })();
      return FR.listLoading;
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
    const frRowState = f => FaultModel.rowState(f, { earliest: frEarliest(), list: FR.list });
    // Called on entering the Faults page and from the 5 s poll: the list is read
    // when the page opens, then every 30 s only while a capture it shows is open.
    async function frRefresh(entering = false) {
      if (state.route !== "faults") return;
      const pending = (state.errors.history || []).concat(state.errors.active || []).some(f => frPendingCapture(f));
      const due = entering ? !FR.list || Date.now() - FR.listAt > 60000 : pending && Date.now() - FR.listAt >= 30000;
      const before = JSON.stringify([frEarliest(), FR.list?.captures?.map(c => [c.id, c.open])]);
      await Promise.all([frLoadEarliest(), due ? frLoadList(true) : null]);
      if (state.route === "faults" && JSON.stringify([frEarliest(), FR.list?.captures?.map(c => [c.id, c.open])]) !== before) render();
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
    function frActions(f) {
      const key = frKey(f), job = FR.jobs[key], st = frRowState(f);
      if (st.kind === "no_time") return `<span class="f-old">No report: the time of this fault isn't known</span>`;
      if (st.kind === "expired") return `<span class="f-old">No report: history from then is no longer kept</span>`;
      if (st.kind === "pending") return `<span class="rep-note">${esc(frReadyText(st.capture))}</span>`;
      if (job && (job.phase === "run" || job.phase === "wait")) {
        return `<span class="rep-busy" role="status" aria-live="polite"><span class="spinner-inline" aria-hidden="true"></span>Generating report<span class="step">· ${esc(job.step || "")}</span></span>`;
      }
      const capId = st.capture?.id || FR.matched[key];
      const blocked = state.unreachable ? "The controller isn't responding" : FR.busy ? "Wait for the other report to finish" : "";
      const fine = st.fine || !!FR.matched[key];
      // No label until the capture list has been read: a guess would be wrong half the time.
      const note = !FR.list ? "" : `<span class="rep-note${fine ? "" : " coarse"}"><span class="dl" aria-hidden="true"></span>${fine ? "Second-by-second data" : "30-second history only"}</span>`;
      const raw = capId ? `<button class="link-btn raw-link" data-action="fault-raw" data-key="${esc(key)}" data-id="${capId}" ${blocked ? `disabled title="${esc(blocked)}"` : ""}>Raw capture (JSON)</button>` : "";
      return `<button class="link-btn rep-btn" data-action="fault-report" data-key="${esc(key)}" ${blocked ? `disabled title="${esc(blocked)}"` : ""}>${FR_ICON}Fault report</button><span class="rep-meta">${note}${raw}</span>`;
    }
    function frMessage(f) {
      const key = frKey(f), job = FR.jobs[key];
      if (!job || job.phase === "run") return `<div class="f-msg"></div>`;
      const again = `<button class="link-btn" data-action="fault-report" data-key="${esc(key)}" ${FR.busy ? "disabled" : ""}>Try again</button>`;
      const dismiss = `<button class="link-btn f-dismiss" data-action="fault-dismiss" data-key="${esc(key)}">Dismiss</button>`;
      if (job.phase === "wait") return `<div class="f-msg warn" role="status"><span>Controller busy. Trying again in ${job.wait} s…</span></div>`;
      if (job.phase === "partial") return `<div class="f-msg warn" role="alert"><span>Report opened, but part of the second-by-second data is missing because the controller was busy.</span>${again}${dismiss}</div>`;
      if (job.phase === "raw") return `<div class="f-msg bad" role="alert"><span>${esc(job.msg)}</span><button class="link-btn" data-action="fault-raw" data-key="${esc(key)}" data-id="${job.id}">Try again</button>${dismiss}</div>`;
      return `<div class="f-msg bad" role="alert"><span>${esc(job.msg)}</span>${again}${dismiss}</div>`;
    }
    // Repaints the Faults page (row state lives in FR, so a re-render keeps it).
    function frPaint() { if (state.route === "faults") render(); }

    // ---- requests: 503 + Retry-After, bounded (R6) ----
    class FrError extends Error {}
    const frWords = e => e?.busy ? "the controller is busy. Try again in a minute"
      : e?.status === 404 ? "it is no longer on the controller"
      : e?.unreachable || e?.timeout || !e?.status ? "the controller stopped answering" : "something went wrong on the controller";
    // GET with at most 3 automatic retries on 503, waiting Retry-After (1-30 s)
    // with a countdown in the row, 120 s overall.
    async function frRetry(fn, key) {
      const deadline = Date.now() + 120000;
      for (let attempt = 0; ; attempt++) {
        try { return await fn(); }
        catch (e) {
          if (e.status !== 503) throw e;
          const wait = Math.min(30, Math.max(1, e.retryAfter || 5));
          if (attempt >= 3 || Date.now() + wait * 1000 > deadline) { const b = new FrError("busy"); b.busy = true; throw b; }
          for (let s = wait; s > 0; s--) {
            FR.jobs[key] = { ...FR.jobs[key], phase: "wait", wait: s }; frPaint();
            await new Promise(r => setTimeout(r, 1000));
          }
          FR.jobs[key] = { ...FR.jobs[key], phase: "run" }; frPaint();
        }
      }
    }
    // A capture download, streamed. A body cut off mid-way keeps what arrived;
    // the model salvages the whole frames before the cut.
    async function frDownload(id) {
      const ctl = new AbortController();
      let timer = setTimeout(() => ctl.abort(), 30000);
      let res;
      try { res = await fetch(`/api/heatpump/fault-captures/${id}`, { signal: ctl.signal }); }
      catch { clearTimeout(timer); const e = new FrError("unreachable"); e.unreachable = true; throw e; }
      if (!res.ok) {
        clearTimeout(timer);
        const e = new FrError(`HTTP ${res.status}`); e.status = res.status;
        e.retryAfter = parseInt(res.headers.get("retry-after") || "", 10) || 0;
        if (res.status === 401) { state.auth.loggedIn = false; render(); }
        throw e;
      }
      const reader = res.body.getReader(), dec = new TextDecoder();
      let text = "", cut = false;
      try {
        for (;;) {
          const { done, value } = await reader.read();
          if (done) break;
          text += dec.decode(value, { stream: true });
          clearTimeout(timer); timer = setTimeout(() => ctl.abort(), 30000);
        }
      } catch { cut = true; }
      finally { clearTimeout(timer); }
      return { text, cut, bytes: text.length };
    }

    // ---- gathering the report ----
    async function frEvents(from) {
      const list = [];
      let offset = 0, total = Infinity, oldest = null;
      while (offset < total) {
        const r = await api(`/api/events?offset=${offset}&limit=128`);
        const evs = r.events || [];
        total = r.total || 0; offset += evs.length;
        for (const e of evs) if (e.timestamp > 0) { list.push(e); oldest = oldest == null ? e.timestamp : Math.min(oldest, e.timestamp); }
        if (!evs.length || (oldest != null && oldest < from)) break;
      }
      list.sort((a, b) => a.timestamp - b.timestamp);
      // Covered from `from` when the log reaches past it or holds every event.
      return { list, from: offset >= total || (oldest != null && oldest < from) ? null : oldest };
    }
    // Finds and reads the fault's capture (R1, R5). Returns null for a
    // 30-second report, with `why` set when the fine data was there but unusable.
    async function frFine(f, key, events) {
      let list = await frLoadList(true);
      if (!list.available) return null;
      for (let pass = 0; pass < 2; pass++) {
        const m = FaultModel.candidates(f, list.captures);
        const tries = m.trigger ? [m.trigger] : m.list;
        if (m.ambiguous || !tries.length || tries.length > 3) return null;
        const hits = [];
        let stale = false;
        for (const c of tries) {
          let got;
          try { got = await frRetry(() => frDownload(c.id), key); }
          catch (e) { if (e.status === 404) { stale = true; continue; } throw e; }
          const parsed = FaultModel.parseCapture(got.text);
          if (!parsed || !FaultModel.validEnvelope(parsed.cap, c)) { if (parsed && parsed.cap?.id != null) stale = true; continue; }
          const sel = FaultModel.selectTrip(f, parsed.cap, events.list);
          if (sel.none) continue;
          // A cut before the selected trip leaves nothing to show for it.
          if (sel.kind === "trigger" ? !parsed.cap.frames.some(x => x.regs && x.t_ms >= 0) : sel.index < 0) continue;
          hits.push({ c, cap: parsed.cap, sel, text: got.cut || parsed.cut ? null : got.text });
        }
        if (stale && !pass) { list = await frLoadList(true); continue; }
        if (hits.length !== 1) return null;
        const h = hits[0];
        if (h.text) FR.raw[h.c.id] = h.text;
        FR.matched[key] = h.c.id;
        return { ...h, cfg: list.config || {} };
      }
      return null;
    }
    async function frBuild(f, key) {
      const step = s => { FR.jobs[key] = { phase: "run", step: FR_STEPS[s] }; frPaint(); };
      const trip = f.occurred;
      step("events");
      const events = await frRetry(() => frEvents(trip - 1800), key);
      step("fine");
      const fine = await frFine(f, key, events);
      step("tel");
      const hist = await frRetry(() => api(`/api/heatpump/temperature-history?window=3600&end=${trip + 600}`), key);
      if (!state.regCatalog) {
        try { const c = await api("/api/heatpump/catalog"); state.regCatalog = { registers: c.registers, bits: c.bits, windows: c.windows }; }
        catch { /* the register table then lists addresses only */ }
      }
      step("save");
      return frData(f, fine, hist, events);
    }
    function frData(f, fine, hist, events) {
      const trip = f.occurred, off = ctlOffset(trip), info = state.info || {}, prefs = state.preferences || {};
      const host = info.hostname || "arctic";
      const help = /^https?:\/\//.test(f.help_url || "") ? f.help_url : null;
      let capture = null;
      if (fine) {
        const dec = FaultModel.decodeFrames(fine.cap, fine.sel);
        const summary = FR.list.captures.find(c => c.id === fine.c.id) || fine.c;
        capture = {
          id: fine.c.id, frames: dec.frames.filter(x => x.t >= -310 && x.t <= 310).map(x => ({ ...x, regs: x.regs.slice(0, 108) })),
          gaps: dec.gaps, coverage: FaultModel.coverage(dec, fine.cap, summary, fine.sel, fine.cfg),
          position: FaultModel.tripPosition(fine.cap, fine.sel),
          captured: (fine.cap.header.episodes || []).find(e => e.code === f.code)?.captured || []
        };
      }
      const spans = (hist.faults || []).filter(x => x.start >= trip - 2400 && x.start <= trip + 900)
        .map(x => ({ start: x.start - trip, end: (x.end || nowEpoch()) - trip, code: x.fault_code || "" }));
      const ev = events.list.filter(e => e.timestamp >= trip - 1800 && e.timestamp <= trip + 1800);
      return {
        meta: { unit: prefs.device_name || host, host, fw: info.version || "", code: f.code || "", label: f.name || f.description || "",
          help, trip, tzOff: off, tzLabel: fmtUtcOffset(off), demo: !!state.errors.demo_mode, generated: nowEpoch(),
          h24: !!use24h(), file: `${frSafe(host)}-fault-${frSafe(f.code)}-${frStamp(trip)}.html`,
          unitPref: prefs.temp_unit === "fahrenheit" ? "F" : "C", logo: frLogo() },
        fault: { code: f.code, occurred: f.occurred, cleared: f.cleared || null },
        capture, catalog: state.regCatalog || null,
        telemetry: (hist.samples || []).filter(s => s.t >= trip - 1830 && s.t <= trip + 630),
        spans, eventsFrom: events.from,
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
      FR.busy = key;
      FR.jobs[key] = { phase: "run", step: FR_STEPS.events };
      frPaint();
      try {
        const data = await frBuild(f, key);
        const blob = new Blob([frHtml(data)], { type: "text/html" });
        const name = data.meta.file;
        if (w && !w.closed) {
          const url = URL.createObjectURL(blob);
          FR.urls.push(url);
          w.location.replace(url);
        } else { frSaveAs(blob, name); toast("Fault report downloaded", "good", { detail: name }); }
        const cov = data.capture?.coverage;
        FR.jobs[key] = cov && !cov.full && (cov.cut || cov.reason === "preempted") ? { phase: "partial" } : null;
      } catch (e) {
        if (w && !w.closed) w.close();
        FR.jobs[key] = { phase: "fail", msg: `Couldn't generate the report: ${frWords(e)}.` };
      } finally {
        FR.busy = null;
        frPaint();
      }
    }
    // Raw capture download from the row, reusing bytes a report already read.
    async function frRaw(key, id) {
      if (FR.busy) return;
      delete FR.jobs[key];
      let text = FR.raw[id];
      try {
        if (!text) {
          FR.busy = key; frPaint();
          const got = await frRetry(() => frDownload(id), key);
          if (got.cut) { const e = new FrError("cut"); e.unreachable = true; throw e; }
          text = got.text;
        }
        frSaveAs(new Blob([text], { type: "application/json" }), `${frSafe(state.info?.hostname)}-fault-capture-${id}.json`);
        toast("Raw capture downloaded", "good");
        FR.jobs[key] = null;
      } catch (e) {
        FR.jobs[key] = { phase: "raw", id, msg: `Couldn't download the raw capture: ${frWords(e).replace(". Try again in a minute", "")}.` };
      } finally {
        if (FR.busy === key) FR.busy = null;
        frPaint();
      }
    }

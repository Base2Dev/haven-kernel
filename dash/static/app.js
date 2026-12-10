(() => {
  "use strict";

  const GANTT_COLS = 30;
  const TS_POINTS = 60;
  const state = {
    connected: false,
    sockPath: "/tmp/haven.sock",
    algo: "rr",
    quantumMs: 100,
    switches: 0,
    queue: [],
    jobs: new Map(),
    gantt: new Map(),
    ganttLastSec: Math.floor(Date.now() / 1000),
    timeseries: [],
    metrics: { avg_wait_ms: null, avg_turnaround_ms: null, avg_response_ms: null },
    storage: { used_pct: 0, used_bytes: 0, total_bytes: 0, quarantine_items: 0, quarantine_bytes: 0 },
    cleanItems: new Map(),
    fsActions: [],
    shellActions: [],
    events: [],
    tierFilter: "ALL",
    paused: false,
  };

  const els = {
    connBadge: document.getElementById("conn-badge"),
    connText: document.getElementById("conn-text"),
    recheckBtn: document.getElementById("recheck-btn"),
    connBanner: document.getElementById("conn-banner"),
    connBannerMsg: document.getElementById("conn-banner-msg"),
    bannerRecheckBtn: document.getElementById("banner-recheck-btn"),
    recheckResult: document.getElementById("recheck-result"),
    recheckResultText: document.getElementById("recheck-result-text"),
    algoPill: document.getElementById("algo-pill"),
    kpiAlgo: document.getElementById("kpi-algo"),
    kpiSchedSub: document.getElementById("kpi-sched-sub"),
    kpiLatency: document.getElementById("kpi-latency"),
    kpiLatencySub: document.getElementById("kpi-latency-sub"),
    kpiStorage: document.getElementById("kpi-storage"),
    kpiStorageFill: document.getElementById("kpi-storage-fill"),
    kpiStorageSub: document.getElementById("kpi-storage-sub"),
    kpiQuarantine: document.getElementById("kpi-quarantine"),
    kpiQuarantineSub: document.getElementById("kpi-quarantine-sub"),
    throughputMeta: document.getElementById("throughput-meta"),
    chartThroughput: document.getElementById("chart-throughput"),
    latencyMeta: document.getElementById("latency-meta"),
    chartLatency: document.getElementById("chart-latency"),
    cleanChartMeta: document.getElementById("clean-chart-meta"),
    chartClean: document.getElementById("chart-clean"),
    queueSummary: document.getElementById("queue-summary"),
    jobsTbody: document.getElementById("jobs-tbody"),
    ganttContainer: document.getElementById("gantt-container"),
    shellMeta: document.getElementById("shell-meta"),
    shellList: document.getElementById("shell-list"),
    cleanList: document.getElementById("clean-list"),
    vaultMeta: document.getElementById("vault-meta"),
    vaultList: document.getElementById("vault-list"),
    eventFeed: document.getElementById("event-feed"),
    themeToggle: document.getElementById("theme-toggle"),
    clearBtn: document.getElementById("clear-btn"),
    pauseBtn: document.getElementById("pause-btn"),
  };

  function formatBytes(bytes) {
    const b = Number(bytes) || 0;
    if (b < 1024) return `${b} B`;
    if (b < 1024 * 1024) return `${(b / 1024).toFixed(1)} KB`;
    if (b < 1024 * 1024 * 1024) return `${(b / (1024 * 1024)).toFixed(1)} MB`;
    return `${(b / (1024 * 1024 * 1024)).toFixed(2)} GB`;
  }

  function escapeHtml(str) {
    return String(str)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function ensureGantt(pid) {
    if (!state.gantt.has(pid)) {
      state.gantt.set(pid, new Array(GANTT_COLS).fill(" "));
    }
    return state.gantt.get(pid);
  }

  function advanceGantt(nowSec) {
    if (nowSec <= state.ganttLastSec) return;
    const steps = Math.min(GANTT_COLS, nowSec - state.ganttLastSec);
    state.ganttLastSec = nowSec;
    for (const [pid, job] of state.jobs.entries()) {
      const slots = ensureGantt(pid);
      const fill =
        job.state === "running"
          ? "#"
          : job.state === "ready" || job.state === "stopped"
            ? "."
            : " ";
      for (let i = 0; i < steps; i++) {
        slots.shift();
        slots.push(fill);
      }
    }
  }

  function countRunnableJobs() {
    let n = 0;
    for (const j of state.jobs.values()) {
      if (j.state === "running" || j.state === "ready") n += 1;
    }
    return n;
  }

  function recordTimeseriesBucket(tsSec, isDispatch, isEvent) {
    const runnable = countRunnableJobs();
    const series = state.timeseries;
    if (series.length === 0) {
      series.push({
        t: tsSec,
        switches: isDispatch ? 1 : 0,
        runnable,
        events: isEvent ? 1 : 0,
      });
      return;
    }
    const last = series[series.length - 1];
    if (tsSec > last.t) {
      const gap = Math.min(TS_POINTS, tsSec - last.t);
      for (let s = 1; s <= gap; s++) {
        const isCur = s === gap;
        series.push({
          t: last.t + s,
          switches: isCur && isDispatch ? 1 : 0,
          runnable,
          events: isCur && isEvent ? 1 : 0,
        });
      }
      while (series.length > TS_POINTS) series.shift();
    } else {
      if (isDispatch) last.switches += 1;
      if (isEvent) last.events += 1;
      if (runnable > last.runnable) last.runnable = runnable;
    }
  }

  function recomputeMetrics() {
    const done = Array.from(state.jobs.values()).filter((j) => j.state === "done");
    if (done.length === 0) return;
    const avgWait = done.reduce((acc, j) => acc + (Number(j.waiting_ms) || 0), 0) / done.length;
    const avgTurn = done.reduce((acc, j) => acc + (Number(j.turnaround_ms) || 0), 0) / done.length;
    state.metrics.avg_wait_ms = Number(avgWait.toFixed(1));
    state.metrics.avg_turnaround_ms = Number(avgTurn.toFixed(1));
  }

  function hydrateSnapshot(snap) {
    state.connected = Boolean(snap.connected);
    state.sockPath = snap.sock_path || "/tmp/haven.sock";
    state.algo = snap.algo || "rr";
    state.quantumMs = Number(snap.quantum_ms) || 100;
    state.switches = Number(snap.switches) || 0;
    state.queue = Array.isArray(snap.queue) ? snap.queue : [];

    state.jobs.clear();
    for (const job of snap.jobs || []) {
      const pid = Number(job.pid);
      if (pid > 0) {
        state.jobs.set(pid, { ...job, pid });
        const slots = ensureGantt(pid);
        if (job.state === "running") slots[GANTT_COLS - 1] = "#";
        else if (job.state === "ready") slots[GANTT_COLS - 1] = ".";
      }
    }

    if (snap.metrics) state.metrics = { ...state.metrics, ...snap.metrics };
    if (snap.storage) state.storage = { ...state.storage, ...snap.storage };
    if (Array.isArray(snap.timeseries) && snap.timeseries.length > 0) {
      state.timeseries = snap.timeseries.slice(-TS_POINTS).map((b) => ({
        t: Number(b.t) || Math.floor(Date.now() / 1000),
        switches: Number(b.switches) || 0,
        runnable: Number(b.runnable) || 0,
        events: Number(b.events) || 0,
      }));
    } else if (state.timeseries.length === 0) {
      recordTimeseriesBucket(Math.floor(Date.now() / 1000), false, false);
    }

    state.cleanItems.clear();
    for (const item of snap.clean_items || []) {
      if (item.path) state.cleanItems.set(item.path, item);
    }
    state.fsActions = Array.isArray(snap.fs_actions) ? snap.fs_actions.slice(0, 40) : [];
    state.shellActions = Array.isArray(snap.shell_actions) ? snap.shell_actions.slice(0, 40) : [];
    state.events = Array.isArray(snap.events) ? snap.events.slice(0, 80) : [];
    renderAll(snap.error || "");
  }

  function applyKernelEvent(ev) {
    if (ev.t) advanceGantt(Math.floor(Number(ev.t)));

    if (!state.paused) {
      state.events.unshift(ev);
      if (state.events.length > 80) state.events.length = 80;
    }

    const type = ev.type;
    const action = ev.action;

    if (type === "snapshot") {
      if (ev.algo) state.algo = ev.algo;
      if (ev.quantum_ms) state.quantumMs = Number(ev.quantum_ms);
      if (ev.switches !== undefined) state.switches = Number(ev.switches);
      if (Array.isArray(ev.queue)) state.queue = ev.queue;
      state.jobs.clear();
      for (const job of ev.jobs || []) {
        const pid = Number(job.pid);
        if (pid > 0) {
          state.jobs.set(pid, { ...job, pid });
          ensureGantt(pid);
        }
      }
      if (ev.avg_wait_ms !== undefined) state.metrics.avg_wait_ms = ev.avg_wait_ms;
      if (ev.avg_turnaround_ms !== undefined) state.metrics.avg_turnaround_ms = ev.avg_turnaround_ms;
      if (ev.storage) state.storage = { ...state.storage, ...ev.storage };
    } else if (type === "sched") {
      if (ev.algo) state.algo = ev.algo;
      if (ev.quantum_ms) state.quantumMs = Number(ev.quantum_ms);
      if (action === "dispatch") state.switches += 1;
      if (ev.switches !== undefined) state.switches = Math.max(state.switches, Number(ev.switches));
      if (Array.isArray(ev.queue)) state.queue = ev.queue;

      const pid = Number(ev.pid || 0);
      if (pid > 0) {
        const job = state.jobs.get(pid) || { pid, name: `pid-${pid}`, prio: 5, state: "ready" };
        if (ev.cpu_ms !== undefined) job.cpu_ms = Number(ev.cpu_ms);
        if (ev.wait_ms !== undefined) job.waiting_ms = Number(ev.wait_ms);
        const slots = ensureGantt(pid);
        if (action === "dispatch") {
          for (const other of state.jobs.values()) {
            if (other.pid !== pid && other.state === "running") other.state = "ready";
          }
          job.state = "running";
          slots[GANTT_COLS - 1] = "#";
        } else if (action === "preempt") {
          job.state = "ready";
          if (slots[GANTT_COLS - 1] === " ") slots[GANTT_COLS - 1] = ".";
        } else if (action === "complete") {
          job.state = "done";
        }
        state.jobs.set(pid, job);
        recomputeMetrics();
      }
    } else if (type === "proc") {
      const pid = Number(ev.pid || 0);
      if (pid > 0) {
        const prev = state.jobs.get(pid) || { pid };
        const merged = { ...prev, ...ev, pid };
        if (action === "exit") merged.state = "done";
        else if (action === "stop") merged.state = "stopped";
        state.jobs.set(pid, merged);
        const slots = ensureGantt(pid);
        if (action === "spawn") slots[GANTT_COLS - 1] = ".";
        recomputeMetrics();
      }
    } else if (type === "clean" && ev.path) {
      const status =
        action === "quarantined" ? "quarantined" : action === "skipped" ? "skipped" : "scanned";
      state.cleanItems.set(ev.path, { ...ev, status });
      if (state.cleanItems.size > 200) {
        const firstKey = state.cleanItems.keys().next().value;
        state.cleanItems.delete(firstKey);
      }
    } else if (type === "fs") {
      state.fsActions.unshift(ev);
      if (state.fsActions.length > 40) state.fsActions.length = 40;
      const bytes = Number(ev.bytes || 0);
      if (action === "quarantine") {
        state.storage.quarantine_items = (state.storage.quarantine_items || 0) + 1;
        state.storage.quarantine_bytes = (state.storage.quarantine_bytes || 0) + bytes;
      } else if (action === "restore" || action === "purge") {
        state.storage.quarantine_items = Math.max(0, (state.storage.quarantine_items || 0) - 1);
        state.storage.quarantine_bytes = Math.max(0, (state.storage.quarantine_bytes || 0) - bytes);
      }
    } else if (type === "shell") {
      state.shellActions.unshift(ev);
      if (state.shellActions.length > 40) state.shellActions.length = 40;
    }

    const evSec = ev.t ? Math.floor(Number(ev.t)) : Math.floor(Date.now() / 1000);
    recordTimeseriesBucket(evSec, type === "sched" && action === "dispatch", true);
    renderAll("");
  }

  function renderAll(errMsg) {
    const algoLabel = String(state.algo || "rr").toUpperCase();
    els.algoPill.textContent = `${algoLabel} ${state.quantumMs}ms`;
    els.kpiAlgo.textContent = algoLabel;
    els.kpiSchedSub.textContent = `${state.quantumMs} ms quantum, ${state.switches} switches`;
    els.queueSummary.textContent = `Ready queue: [${state.queue.join(", ")}]`;

    if (state.connected) {
      els.connBadge.classList.add("conn-live");
      els.connBadge.classList.remove("conn-waiting");
      els.connText.textContent = `Live: ${state.sockPath}`;
      els.connBanner.hidden = true;
      if (els.recheckResult && els.recheckResult.classList.contains("is-fail")) {
        els.recheckResult.hidden = true;
      }
    } else {
      els.connBadge.classList.remove("conn-live");
      els.connBadge.classList.add("conn-waiting");
      els.connText.textContent = "Waiting for kernel socket";
      els.connBanner.hidden = false;
      els.connBannerMsg.textContent =
        `Not connected to ${state.sockPath}` +
        (errMsg ? ` (${errMsg}). ` : ". ") +
        "Start ./build/haven or ./build/fake_events in a terminal; dashboard auto-connects.";
    }

    if (state.metrics.avg_wait_ms !== null && state.metrics.avg_turnaround_ms !== null) {
      els.kpiLatency.textContent = `${state.metrics.avg_wait_ms} / ${state.metrics.avg_turnaround_ms} ms`;
      els.kpiLatencySub.textContent = "Avg waiting / turnaround";
    } else {
      els.kpiLatency.textContent = "--";
      els.kpiLatencySub.textContent = "Waiting for completed jobs";
    }

    const usedPct = Math.max(0, Math.min(100, Number(state.storage.used_pct) || 0));
    els.kpiStorage.textContent = `${usedPct}%`;
    if (els.kpiStorageFill) {
      els.kpiStorageFill.style.width = `${usedPct}%`;
      els.kpiStorageFill.classList.toggle("is-warn", usedPct >= 75 && usedPct < 90);
      els.kpiStorageFill.classList.toggle("is-crit", usedPct >= 90);
    }
    if (state.storage.total_bytes > 0) {
      els.kpiStorageSub.textContent = `${formatBytes(state.storage.used_bytes)} of ${formatBytes(state.storage.total_bytes)} used`;
    } else {
      els.kpiStorageSub.textContent = "Host filesystem usage";
    }

    const qCount = Number(state.storage.quarantine_items) || 0;
    els.kpiQuarantine.textContent = `${qCount} item${qCount === 1 ? "" : "s"}`;
    els.kpiQuarantineSub.textContent = `${formatBytes(state.storage.quarantine_bytes || 0)} quarantined`;

    renderThroughputChart();
    renderLatencyChart();
    renderCleanChart();
    renderJobsTable();
    renderGantt();
    renderShellList();
    renderCleanList();
    renderVaultList();
    renderEventFeed();
  }

  function orderedJobsList() {
    const all = Array.from(state.jobs.values()).sort((a, b) => a.pid - b.pid);
    const active = all.filter((j) => j.state !== "done");
    const done = all.filter((j) => j.state === "done").reverse();
    return [...active, ...done];
  }

  function renderThroughputChart() {
    if (!els.chartThroughput) return;
    const nowSec = Math.floor(Date.now() / 1000);
    const bySec = new Map();
    for (const b of state.timeseries) bySec.set(b.t, b);

    const pts = [];
    const fallbackRunnable = countRunnableJobs();
    for (let i = TS_POINTS - 1; i >= 0; i--) {
      const t = nowSec - i;
      const found = bySec.get(t);
      pts.push({
        switches: found ? found.switches : 0,
        runnable: found ? found.runnable : i === 0 ? fallbackRunnable : 0,
      });
    }

    const curSw = pts[pts.length - 1].switches;
    const peakSw = Math.max(0, ...pts.map((p) => p.switches));
    const maxY = Math.max(4, peakSw, ...pts.map((p) => p.runnable));
    const curRun = countRunnableJobs();
    if (els.throughputMeta) {
      els.throughputMeta.textContent = `${curSw} sw/s (peak ${peakSw}) | ${curRun} active`;
    }

    const W = 340;
    const H = 122;
    const padL = 24;
    const padR = 6;
    const padT = 8;
    const padB = 18;
    const plotW = W - padL - padR;
    const plotH = H - padT - padB;

    const xAt = (idx) => padL + (idx / (TS_POINTS - 1)) * plotW;
    const yAt = (val) => padT + plotH - Math.min(1, Math.max(0, val / maxY)) * plotH;

    const swCoords = pts.map((p, i) => `${xAt(i).toFixed(1)},${yAt(p.switches).toFixed(1)}`);
    const qCoords = pts.map((p, i) => `${xAt(i).toFixed(1)},${yAt(p.runnable).toFixed(1)}`);
    const areaPath = `M ${xAt(0).toFixed(1)},${(padT + plotH).toFixed(1)} L ${swCoords.join(" L ")} L ${xAt(TS_POINTS - 1).toFixed(1)},${(padT + plotH).toFixed(1)} Z`;

    const midY = (padT + plotH / 2).toFixed(1);
    const botY = (padT + plotH).toFixed(1);

    els.chartThroughput.innerHTML = `
      <svg class="ts-svg" viewBox="0 0 ${W} ${H}" role="img" aria-label="60-second scheduler throughput graph">
        <line class="ts-grid-line" x1="${padL}" y1="${padT}" x2="${W - padR}" y2="${padT}"></line>
        <line class="ts-grid-line" x1="${padL}" y1="${midY}" x2="${W - padR}" y2="${midY}"></line>
        <line class="ts-grid-line" x1="${padL}" y1="${botY}" x2="${W - padR}" y2="${botY}"></line>
        <text class="ts-axis-label" x="0" y="${padT + 3}">${maxY}</text>
        <text class="ts-axis-label" x="0" y="${Number(midY) + 3}">${Math.round(maxY / 2)}</text>
        <text class="ts-axis-label" x="0" y="${botY}">0</text>
        <text class="ts-axis-label" x="${padL}" y="${H - 2}">-60s</text>
        <text class="ts-axis-label" x="${(padL + plotW / 2 - 10).toFixed(1)}" y="${H - 2}">-30s</text>
        <text class="ts-axis-label" x="${W - padR - 18}" y="${H - 2}">now</text>
        <path class="ts-area-sw" d="${areaPath}"></path>
        <polyline class="ts-line-q" points="${qCoords.join(" ")}"></polyline>
        <polyline class="ts-line-sw" points="${swCoords.join(" ")}"></polyline>
      </svg>
      <div class="chart-legend">
        <div class="legend-items">
          <span class="legend-item"><span class="legend-swatch swatch-run"></span>Switches/s</span>
          <span class="legend-item"><span class="legend-swatch swatch-queue"></span>Runnable jobs</span>
        </div>
        <span class="font-mono">total ${escapeHtml(state.switches)} sw</span>
      </div>`;
  }

  function renderLatencyChart() {
    if (!els.chartLatency) return;
    const list = orderedJobsList().slice(0, 6);
    if (list.length === 0) {
      if (els.latencyMeta) els.latencyMeta.textContent = "No jobs yet";
      els.chartLatency.innerHTML =
        '<p class="empty-state">Run <code>demo</code> to compare per-process CPU vs wait time.</p>';
      return;
    }

    let totalCpu = 0;
    let totalWait = 0;
    let maxSpan = 1;
    for (const j of list) {
      const cpu = Number(j.cpu_ms) || 0;
      const wait = Number(j.waiting_ms) || 0;
      totalCpu += cpu;
      totalWait += wait;
      if (cpu + wait > maxSpan) maxSpan = cpu + wait;
    }
    const utilPct = totalCpu + totalWait > 0 ? Math.round((totalCpu * 100) / (totalCpu + totalWait)) : 0;
    if (els.latencyMeta) els.latencyMeta.textContent = `${utilPct}% avg CPU share`;

    const rowsHtml = list
      .map((j) => {
        const cpu = Number(j.cpu_ms) || 0;
        const wait = Number(j.waiting_ms) || 0;
        const cpuPct = ((cpu / maxSpan) * 100).toFixed(1);
        const waitPct = ((wait / maxSpan) * 100).toFixed(1);
        return `<div class="bar-stack-row">
          <span class="bar-stack-label font-mono" title="PID ${escapeHtml(j.pid)} ${escapeHtml(j.name || "")}">P${escapeHtml(j.pid)} ${escapeHtml(j.name || "proc")}</span>
          <div class="bar-stack-track" title="CPU ${cpu} ms | Wait ${wait} ms">
            <span class="bar-seg-cpu" style="width:${cpuPct}%"></span>
            <span class="bar-seg-wait" style="width:${waitPct}%"></span>
          </div>
          <span class="bar-stack-val font-mono">${cpu}/${wait}ms</span>
        </div>`;
      })
      .join("");

    els.chartLatency.innerHTML = `
      <div class="bar-stack-list">${rowsHtml}</div>
      <div class="chart-legend">
        <div class="legend-items">
          <span class="legend-item"><span class="legend-swatch swatch-run"></span>CPU time</span>
          <span class="legend-item"><span class="legend-swatch swatch-wait"></span>Queue wait</span>
        </div>
        <span class="font-mono">CPU / Wait</span>
      </div>`;
  }

  function renderCleanChart() {
    if (!els.chartClean) return;
    const items = Array.from(state.cleanItems.values());
    if (items.length === 0) {
      if (els.cleanChartMeta) els.cleanChartMeta.textContent = "0 scanned";
      els.chartClean.innerHTML =
        '<p class="empty-state">Run <code>scan</code> or <code>demo clean</code> to chart risk tiers.</p>';
      return;
    }

    const tiers = { SAFE: 0, CAUTION: 0, SENSITIVE: 0, BLOCKED: 0 };
    const cats = new Map();
    let reclaimBytes = 0;

    for (const it of items) {
      const t = String(it.tier || "SAFE").toUpperCase();
      if (tiers[t] !== undefined) tiers[t] += 1;
      else tiers.CAUTION += 1;

      const b = Number(it.bytes) || 0;
      if (t !== "BLOCKED") reclaimBytes += b;

      const cat = String(it.category || "Other");
      const prev = cats.get(cat) || { count: 0, bytes: 0 };
      prev.count += 1;
      prev.bytes += b;
      cats.set(cat, prev);
    }

    const total = items.length;
    if (els.cleanChartMeta) {
      els.cleanChartMeta.textContent = `${total} files | ${formatBytes(reclaimBytes)}`;
    }

    const R = 36;
    const C = 2 * Math.PI * R;
    const segDefs = [
      { count: tiers.SAFE, color: "var(--state-run-slot)" },
      { count: tiers.CAUTION + tiers.SENSITIVE, color: "var(--state-warn)" },
      { count: tiers.BLOCKED, color: "var(--state-stop)" },
    ];
    let offset = 0;
    const arcs = segDefs
      .filter((s) => s.count > 0)
      .map((s) => {
        const len = (s.count / total) * C;
        const svg = `<circle class="donut-seg" cx="48" cy="48" r="${R}" stroke="${s.color}" stroke-dasharray="${len.toFixed(2)} ${(C - len).toFixed(2)}" stroke-dashoffset="${(-offset).toFixed(2)}"></circle>`;
        offset += len;
        return svg;
      })
      .join("");

    const topCats = Array.from(cats.entries())
      .sort((a, b) => b[1].bytes - a[1].bytes || b[1].count - a[1].count)
      .slice(0, 4);
    const maxCatMetric = Math.max(
      1,
      ...topCats.map(([, v]) => (reclaimBytes > 0 ? v.bytes : v.count))
    );
    const catHtml = topCats
      .map(([name, v]) => {
        const metric = reclaimBytes > 0 ? v.bytes : v.count;
        const pct = Math.max(6, Math.round((metric / maxCatMetric) * 100));
        return `<div class="cat-row">
          <div class="cat-row-head font-mono">
            <span>${escapeHtml(name)} (${v.count})</span>
            <span>${formatBytes(v.bytes)}</span>
          </div>
          <div class="cat-track"><div class="cat-fill" style="width:${pct}%"></div></div>
        </div>`;
      })
      .join("");

    els.chartClean.innerHTML = `
      <div class="clean-viz">
        <div class="donut-wrap">
          <svg class="donut-svg" viewBox="0 0 96 96" aria-label="SmartClean risk tier breakdown">
            <circle class="donut-bg" cx="48" cy="48" r="${R}"></circle>
            ${arcs}
          </svg>
          <div class="donut-center font-mono">
            <span class="donut-total">${total}</span>
            <span class="donut-sub">files</span>
          </div>
        </div>
        <div class="cat-bars">${catHtml}</div>
      </div>
      <div class="chart-legend">
        <div class="legend-items">
          <span class="legend-item"><span class="legend-swatch swatch-run"></span>Safe ${tiers.SAFE}</span>
          <span class="legend-item"><span class="legend-swatch swatch-wait"></span>Review ${tiers.CAUTION + tiers.SENSITIVE}</span>
          <span class="legend-item"><span class="legend-swatch swatch-stop"></span>Blocked ${tiers.BLOCKED}</span>
        </div>
      </div>`;
  }

  function renderJobsTable() {
    const recent = orderedJobsList().slice(0, 14);
    if (recent.length === 0) {
      els.jobsTbody.innerHTML =
        '<tr class="empty-row"><td colspan="7">No scheduled processes yet. Run <code>demo</code> or <code>run -p 1 ./build/cpu_burn 25000</code> in Haven.</td></tr>';
      return;
    }
    els.jobsTbody.innerHTML = recent
      .map((j) => {
        const st = escapeHtml(j.state || "ready");
        return `<tr>
          <td class="font-mono">${escapeHtml(j.pid)}</td>
          <td>${escapeHtml(j.name || "proc")}</td>
          <td class="font-mono">${escapeHtml(j.prio ?? 5)}</td>
          <td><span class="badge badge-${st}">${st.toUpperCase()}</span></td>
          <td class="num font-mono">${escapeHtml(j.cpu_ms ?? 0)} ms</td>
          <td class="num font-mono">${escapeHtml(j.waiting_ms ?? 0)} ms</td>
          <td class="num font-mono">${escapeHtml(j.turnaround_ms ?? 0)} ms</td>
        </tr>`;
      })
      .join("");
  }

  function renderGantt() {
    const list = orderedJobsList().slice(0, 10);
    if (list.length === 0) {
      els.ganttContainer.innerHTML =
        '<p class="empty-state">Timeline populates as processes are dispatched.</p>';
      return;
    }
    els.ganttContainer.innerHTML = list
      .map((j) => {
        const slots = ensureGantt(j.pid);
        const cells = slots
          .map((ch) => {
            const cls = ch === "#" ? "slot-run" : ch === "." ? "slot-wait" : "";
            return `<span class="gantt-slot ${cls}"></span>`;
          })
          .join("");
        return `<div class="gantt-row">
          <span class="gantt-label font-mono">P${escapeHtml(j.pid)} ${escapeHtml(j.name || "")}</span>
          <div class="gantt-track" aria-hidden="true">${cells}</div>
          <span class="gantt-cpu font-mono">${escapeHtml(j.cpu_ms ?? 0)}ms</span>
        </div>`;
      })
      .join("");
  }

  function renderShellList() {
    if (!els.shellList) return;
    if (state.shellActions.length === 0) {
      if (els.shellMeta) els.shellMeta.textContent = "0 commands";
      els.shellList.innerHTML =
        '<p class="empty-state">No shell pipelines or jobs streamed yet. Run <code>demo shell</code> or select <strong>Shell Engine</strong> in the <code>F3</code> menu.</p>';
      return;
    }

    const pipes = state.shellActions.filter((e) => (Number(e.stages) || 0) > 1).length;
    const bgs = state.shellActions.filter((e) => e.bg === true || String(e.action || "").startsWith("job_")).length;
    if (els.shellMeta) {
      els.shellMeta.textContent = `${state.shellActions.length} events | ${pipes} pipe | ${bgs} job-ctrl`;
    }

    els.shellList.innerHTML = state.shellActions
      .slice(0, 25)
      .map((ev) => {
        const act = String(ev.action || "exec");
        const stages = Number(ev.stages) || 1;
        let badgeCls = "badge-info";
        let badgeText = act.toUpperCase();
        if (act === "exec") {
          if (stages > 1) {
            badgeCls = "badge-running";
            badgeText = `${stages}-STAGE PIPE`;
          } else if (ev.bg) {
            badgeCls = "badge-ready";
            badgeText = "BG EXEC";
          } else {
            badgeText = "EXEC";
          }
        } else if (act === "job_stopped") {
          badgeCls = "badge-stopped";
          badgeText = "JOB STOPPED";
        } else if (act === "job_continued") {
          badgeCls = "badge-running";
          badgeText = "JOB RESUMED";
        } else if (act === "job_done") {
          badgeCls = "badge-done";
          badgeText = "JOB DONE";
        } else if (act === "builtin") {
          badgeText = "BUILTIN";
        }

        const cmd = escapeHtml(ev.cmd || "(command)");
        const metaParts = [];
        if (ev.job_id !== undefined) metaParts.push(`job %${escapeHtml(ev.job_id)}`);
        if (ev.pgid !== undefined) metaParts.push(`pgid ${escapeHtml(ev.pgid)}`);
        if (ev.stages !== undefined) metaParts.push(`${stages} stage${stages === 1 ? "" : "s"}`);
        if (ev.bg !== undefined) metaParts.push(ev.bg ? "background (&)" : "foreground");
        if (metaParts.length === 0) metaParts.push("in-process shell builtin");

        return `<div class="clean-item">
          <div class="clean-top">
            <span class="clean-path font-mono" title="${cmd}">$ ${cmd}</span>
            <span class="badge ${badgeCls}">${escapeHtml(badgeText)}</span>
          </div>
          <div class="clean-meta font-mono">${metaParts.join(" | ")}</div>
        </div>`;
      })
      .join("");
  }

  function renderVaultList() {
    if (!els.vaultList) return;
    if (state.fsActions.length === 0) {
      if (els.vaultMeta) els.vaultMeta.textContent = "0 actions";
      els.vaultList.innerHTML =
        '<p class="empty-state">No reversible filesystem actions streamed yet. Run <code>demo undo</code>, <code>rm</code>, <code>mv</code>, or <code>restore</code> in Haven.</p>';
      return;
    }

    if (els.vaultMeta) {
      els.vaultMeta.textContent = `${state.fsActions.length} action${state.fsActions.length === 1 ? "" : "s"}`;
    }

    els.vaultList.innerHTML = state.fsActions
      .slice(0, 25)
      .map((ev) => {
        const act = String(ev.action || "quarantine").toLowerCase();
        let badgeCls = "badge-ready";
        if (act === "restore" || act === "undo_move") badgeCls = "badge-running";
        else if (act === "purge") badgeCls = "badge-stopped";
        else if (act === "move") badgeCls = "badge-info";

        const path = escapeHtml(ev.path || "(path)");
        const qid = ev.qid ? `qid ${escapeHtml(ev.qid)}` : "reversible op";
        return `<div class="clean-item">
          <div class="clean-top">
            <span class="clean-path font-mono" title="${path}">${path}</span>
            <span class="badge ${badgeCls}">${escapeHtml(act.toUpperCase())}</span>
          </div>
          <div class="clean-meta font-mono">${formatBytes(ev.bytes || 0)} | ${qid}</div>
        </div>`;
      })
      .join("");
  }

  function renderCleanList() {
    const all = Array.from(state.cleanItems.values()).reverse();
    const filtered =
      state.tierFilter === "ALL" ? all : all.filter((it) => it.tier === state.tierFilter);
    if (filtered.length === 0) {
      els.cleanList.innerHTML =
        '<p class="empty-state">No matching SmartClean items. Run <code>scan</code>, <code>clean</code>, or <code>demo clean</code> in Haven.</p>';
      return;
    }
    els.cleanList.innerHTML = filtered
      .slice(0, 40)
      .map((it) => {
        const tier = escapeHtml(it.tier || "SAFE");
        const statusLabel = it.status === "quarantined" ? " [quarantined]" : it.status === "skipped" ? " [skipped]" : "";
        return `<div class="clean-item">
          <div class="clean-top">
            <span class="clean-path font-mono" title="${escapeHtml(it.path)}">${escapeHtml(it.path)}</span>
            <span class="badge badge-${tier}">${tier}</span>
          </div>
          <div class="clean-meta">
            <span class="font-mono">${escapeHtml(it.category || "Item")} | ${formatBytes(it.bytes)} | score ${escapeHtml(it.score ?? 0)}${escapeHtml(statusLabel)}</span>
            <span> - ${escapeHtml(it.reason || "")}</span>
          </div>
        </div>`;
      })
      .join("");
  }

  function renderEventFeed() {
    if (state.events.length === 0) {
      els.eventFeed.innerHTML =
        '<p class="empty-state">Waiting for JSON events from /tmp/haven.sock...</p>';
      return;
    }
    els.eventFeed.innerHTML = state.events
      .slice(0, 35)
      .map((ev) => {
        const seq = ev.seq !== undefined ? `#${ev.seq}` : "";
        const summary = JSON.stringify(ev);
        return `<div class="event-line"><span class="event-tag">${escapeHtml(seq)} ${escapeHtml(ev.type || "")}:${escapeHtml(ev.action || "")}</span> ${escapeHtml(summary)}</div>`;
      })
      .join("");
  }

  function initTheme() {
    const saved = localStorage.getItem("haven-theme");
    if (saved === "light" || saved === "dark") {
      document.documentElement.setAttribute("data-theme", saved);
    }
    updateThemeButton();
    els.themeToggle.addEventListener("click", () => {
      const current = document.documentElement.getAttribute("data-theme");
      const prefersLight = window.matchMedia("(prefers-color-scheme: light)").matches;
      const effectiveDark = current ? current === "dark" : !prefersLight;
      const next = effectiveDark ? "light" : "dark";
      document.documentElement.setAttribute("data-theme", next);
      localStorage.setItem("haven-theme", next);
      updateThemeButton();
    });
  }

  function updateThemeButton() {
    const current = document.documentElement.getAttribute("data-theme");
    const prefersLight = window.matchMedia("(prefers-color-scheme: light)").matches;
    const isDark = current ? current === "dark" : !prefersLight;
    els.themeToggle.textContent = isDark ? "Light mode" : "Dark mode";
  }

  function bindControls() {
    document.querySelectorAll(".filter-btn").forEach((btn) => {
      btn.addEventListener("click", () => {
        document.querySelectorAll(".filter-btn").forEach((b) => b.classList.remove("is-active"));
        btn.classList.add("is-active");
        state.tierFilter = btn.getAttribute("data-tier") || "ALL";
        renderCleanList();
      });
    });

    els.pauseBtn.addEventListener("click", () => {
      state.paused = !state.paused;
      els.pauseBtn.textContent = state.paused ? "Resume feed" : "Pause feed";
    });

    els.clearBtn.addEventListener("click", () => {
      state.events = [];
      state.cleanItems.clear();
      state.fsActions = [];
      state.shellActions = [];
      renderCleanChart();
      renderShellList();
      renderCleanList();
      renderVaultList();
      renderEventFeed();
    });

    if (els.recheckBtn) {
      els.recheckBtn.addEventListener("click", recheckConnection);
    }
    if (els.bannerRecheckBtn) {
      els.bannerRecheckBtn.addEventListener("click", recheckConnection);
    }
  }

  let recheckHideTimer = null;
  let sseSource = null;

  function showRecheckBanner(ok, text) {
    if (!els.recheckResult || !els.recheckResultText) return;
    if (recheckHideTimer) {
      clearTimeout(recheckHideTimer);
      recheckHideTimer = null;
    }
    els.recheckResult.hidden = false;
    els.recheckResult.classList.toggle("is-ok", Boolean(ok));
    els.recheckResult.classList.toggle("is-fail", !ok);
    els.recheckResultText.textContent = text;
    if (ok) {
      recheckHideTimer = setTimeout(() => {
        if (els.recheckResult) els.recheckResult.hidden = true;
      }, 6000);
    }
  }

  async function recheckConnection() {
    const btns = [els.recheckBtn, els.bannerRecheckBtn].filter(Boolean);
    const prevLabels = btns.map((b) => b.textContent);
    btns.forEach((b) => {
      b.disabled = true;
      b.textContent = "Checking...";
    });

    try {
      const resp = await fetch("/api/recheck", { method: "POST", cache: "no-store" });
      if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
      const res = await resp.json();

      try {
        const snapResp = await fetch("/api/state", { cache: "no-store" });
        if (snapResp.ok) {
          hydrateSnapshot(await snapResp.json());
        }
      } catch (_) {}

      if (!sseSource || sseSource.readyState === 2) {
        connectSSE();
      }

      if (res.connected) {
        const parts = [`Connected to Haven TUI (${res.sock_path})`];
        if (res.connected_for_s !== null && res.connected_for_s !== undefined) {
          parts.push(`uptime ${res.connected_for_s}s`);
        }
        if (res.last_event_age_s !== null && res.last_event_age_s !== undefined) {
          parts.push(`last event ${res.last_event_age_s}s ago`);
        }
        showRecheckBanner(true, parts.join(" | "));
      } else {
        showRecheckBanner(false, res.message || res.error || "Haven TUI is not connected");
      }
    } catch (err) {
      showRecheckBanner(false, `Dashboard server unreachable (${err && err.message ? err.message : "error"})`);
    } finally {
      btns.forEach((b, idx) => {
        b.disabled = false;
        b.textContent = prevLabels[idx];
      });
    }
  }

  function connectSSE() {
    if (sseSource) {
      try {
        sseSource.close();
      } catch (_) {}
    }
    const es = new EventSource("/events");
    sseSource = es;
    es.addEventListener("state", (msg) => {
      try {
        hydrateSnapshot(JSON.parse(msg.data));
      } catch (_) {}
    });
    es.addEventListener("kernel", (msg) => {
      try {
        applyKernelEvent(JSON.parse(msg.data));
      } catch (_) {}
    });
    es.addEventListener("status", (msg) => {
      try {
        const s = JSON.parse(msg.data);
        state.connected = Boolean(s.connected);
        if (s.sock_path) state.sockPath = s.sock_path;
        if (s.storage) state.storage = { ...state.storage, ...s.storage };
        renderAll(s.error || "");
      } catch (_) {}
    });
    es.onerror = () => {
      state.connected = false;
      renderAll("SSE reconnecting");
    };
  }

  initTheme();
  bindControls();
  connectSSE();
  setInterval(() => {
    const nowSec = Math.floor(Date.now() / 1000);
    advanceGantt(nowSec);
    recordTimeseriesBucket(nowSec, false, false);
    renderThroughputChart();
    if (state.jobs.size > 0) renderGantt();
  }, 1000);
})();

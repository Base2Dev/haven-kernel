(() => {
  "use strict";

  const GANTT_COLS = 30;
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
    metrics: { avg_wait_ms: null, avg_turnaround_ms: null, avg_response_ms: null },
    storage: { used_pct: 0, used_bytes: 0, total_bytes: 0, quarantine_items: 0, quarantine_bytes: 0 },
    cleanItems: new Map(),
    events: [],
    tierFilter: "ALL",
    paused: false,
  };

  const els = {
    connBadge: document.getElementById("conn-badge"),
    connText: document.getElementById("conn-text"),
    connBanner: document.getElementById("conn-banner"),
    connBannerMsg: document.getElementById("conn-banner-msg"),
    algoPill: document.getElementById("algo-pill"),
    kpiAlgo: document.getElementById("kpi-algo"),
    kpiSchedSub: document.getElementById("kpi-sched-sub"),
    kpiLatency: document.getElementById("kpi-latency"),
    kpiLatencySub: document.getElementById("kpi-latency-sub"),
    kpiStorage: document.getElementById("kpi-storage"),
    kpiStorageSub: document.getElementById("kpi-storage-sub"),
    kpiQuarantine: document.getElementById("kpi-quarantine"),
    kpiQuarantineSub: document.getElementById("kpi-quarantine-sub"),
    queueSummary: document.getElementById("queue-summary"),
    jobsTbody: document.getElementById("jobs-tbody"),
    ganttContainer: document.getElementById("gantt-container"),
    cleanList: document.getElementById("clean-list"),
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

    state.cleanItems.clear();
    for (const item of snap.clean_items || []) {
      if (item.path) state.cleanItems.set(item.path, item);
    }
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
      if (ev.switches !== undefined) state.switches = Math.max(state.switches, Number(ev.switches));
      if (Array.isArray(ev.queue)) state.queue = ev.queue;

      const pid = Number(ev.pid || 0);
      if (pid > 0) {
        const job = state.jobs.get(pid) || { pid, name: `pid-${pid}`, prio: 5, state: "ready" };
        if (ev.cpu_ms !== undefined) job.cpu_ms = Number(ev.cpu_ms);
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
      const bytes = Number(ev.bytes || 0);
      if (action === "quarantine") {
        state.storage.quarantine_items = (state.storage.quarantine_items || 0) + 1;
        state.storage.quarantine_bytes = (state.storage.quarantine_bytes || 0) + bytes;
      } else if (action === "restore" || action === "purge") {
        state.storage.quarantine_items = Math.max(0, (state.storage.quarantine_items || 0) - 1);
        state.storage.quarantine_bytes = Math.max(0, (state.storage.quarantine_bytes || 0) - bytes);
      }
    }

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

    const usedPct = Number(state.storage.used_pct) || 0;
    els.kpiStorage.textContent = `${usedPct}%`;
    if (state.storage.total_bytes > 0) {
      els.kpiStorageSub.textContent = `${formatBytes(state.storage.used_bytes)} of ${formatBytes(state.storage.total_bytes)} used`;
    } else {
      els.kpiStorageSub.textContent = "Host filesystem usage";
    }

    const qCount = Number(state.storage.quarantine_items) || 0;
    els.kpiQuarantine.textContent = `${qCount} item${qCount === 1 ? "" : "s"}`;
    els.kpiQuarantineSub.textContent = `${formatBytes(state.storage.quarantine_bytes || 0)} quarantined`;

    renderJobsTable();
    renderGantt();
    renderCleanList();
    renderEventFeed();
  }

  function renderJobsTable() {
    const list = Array.from(state.jobs.values()).sort((a, b) => a.pid - b.pid);
    if (list.length === 0) {
      els.jobsTbody.innerHTML =
        '<tr class="empty-row"><td colspan="7">No scheduled processes yet. Run <code>demo</code> or <code>run -p 1 ./build/cpu_burn 25000</code> in Haven.</td></tr>';
      return;
    }
    const recent = list.slice(-14).reverse();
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
    const list = Array.from(state.jobs.values()).sort((a, b) => a.pid - b.pid).slice(-10);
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
      renderCleanList();
      renderEventFeed();
    });
  }

  function connectSSE() {
    const es = new EventSource("/events");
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
    advanceGantt(Math.floor(Date.now() / 1000));
    if (state.jobs.size > 0) renderGantt();
  }, 1000);
})();

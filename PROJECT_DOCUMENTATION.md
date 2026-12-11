# Haven Kernel — Final Project Documentation

- **Course:** Operating Systems
- **Supervisor:** Furqan Ahmed Ghauri
- **Public GitHub Repository:** https://github.com/Base2Dev/haven-kernel
- **Clone URL:** `git clone https://github.com/Base2Dev/haven-kernel.git`
- **Active Branch:** `dev-b/sched-smartclean`
- **One-Command Launcher:** `./start.sh`
- **Presentation Decks:** [presentation.html](presentation.html) (Browser / PDF) · [haven-kernel-presentation.pptx](haven-kernel-presentation.pptx) (PowerPoint 16:9)

---

## 1. Executive Summary & Team Ownership

**Haven Kernel** is an integrated Linux systems programming project written in strict **C11 (`-std=c11 -Wall -Wextra -Werror`)** with a zero-dependency **Python 3 + HTML/CSS/SVG/JS** web telemetry dashboard. It demonstrates core operating systems principles—process creation, pipelines, signal safety, preemptive CPU scheduling, filesystem traversal, atomic storage recovery, and IPC—inside one cohesive runtime.

| Role | Team Member | Registration No. | Owned Directories | Primary Deliverables |
| :--- | :--- | :--- | :--- | :--- |
| **Developer A** | Hunnya Sarfraz | `09-134252-021` | `shell/`, `undo/`, `tui/`, `Makefile` | Single-threaded `poll()` loop, POSIX parser/executor/jobs, non-blocking `bg_tasks`, atomic quarantine vault & `fsync` log (`rm`/`mv`/`undo`/`redo`), interactive `ncurses` TUI & `F3` menus |
| **Developer B** | Ahmad Jahangir | `09-134242-004` | `sched/`, `clean/`, `dash/`, `tools/` | `timerfd` + `SIGSTOP`/`SIGCONT` scheduler (RR, Priority + Aging, 3-level MLFQ), SmartClean staged SHA-256 & OS safety engine, HTTP + SSE Web Dashboard with live graphs, `cpu_burn`/`io_burn`/`fake_events` |
| **Shared (Frozen)** | Both | — | `include/` | `events.h`, `haven_types.h`, `module_api.h` |

---

## 2. System Architecture & End-to-End Operational Flow

Haven uses a **single-threaded, non-blocking `poll()` event loop** in `shell/main.c` paired with an asynchronous JSON **Event Bus** (`shell/event_bus.c`) listening on `/tmp/haven.sock`.

```text
+---------------------------------------------------------------------------------+
|                         USER INPUT (TTY / PTY / F3 Choice Menu)                 |
+----------------------------------------+----------------------------------------+
                                         |
                                         v
+---------------------------------------------------------------------------------+
|                     Main poll() Event Loop  (shell/main.c)                      |
|  1. STDIN_FILENO  |  2. SIGCHLD/SIGWINCH Self-Pipes  |  3. timerfd  |  4. IPC   |
+------+--------------------+-------------------+---------------+---------+-------+
       |                    |                   |                         |
       v                    v                   v                         |
+--------------+   +------------------+  +---------------+                |
| Shell Engine |   |  CPU Scheduler   |  |  SmartClean   |                |
| parser.c     |   |  sched.c         |  |  bg_tasks.c   |                |
| executor.c   |   |  raise(SIGSTOP)  |  |  nftw()       |                |
| fork/pipe/   |   |  timerfd tick -> |  |  Size->4KB->  |                |
| dup2/setpgid |   |  SIGSTOP/SIGCONT |  |  Full SHA-256 |                |
| tcsetpgrp    |   |  /proc/<pid>/stat|  |  OS/fd Guards |                |
+------+-------+   +--------+---------+  +-------+-------+                |
       |                    |                    |                        |
       | (rm / mv)          |                    | (SAFE files)           |
       +--------------------+--------------------+                        |
                            |                                             |
                            v                                             |
                 +-----------------------+                                |
                 |   Undo & Quarantine   |                                |
                 |   rename() / EXDEV    |                                |
                 |   ~/.haven/quarantine |                                |
                 |   fsync() Batch Log   |                                |
                 +-----------+-----------+                                |
                             |                                            |
                             v  (All modules emit structured JSON)        |
                 +-----------------------------------------------+        |
                 |  haven_emit_event()  ->  /tmp/haven.sock      |<-------+
                 +---------------+-------------------------------+
                                 |
               +-----------------+-----------------+
               v                                   v
+------------------------------+   +-------------------------------+
| ncurses TUI (tui/tui.c)      |   | Web Dashboard (dash/server.py)|
| - Active-first queue + stats |   | - HTTP + SSE (/events)        |
| - 30s CPU Gantt timeline     |   | - 60s Throughput SVG graph    |
| - Storage & quarantine bar   |   | - CPU vs Wait stacked bars    |
| - F3 all-module menu         |   | - SmartClean Risk Donut       |
|                              |   | - Shell Engine & Vault logs   |
+------------------------------+   +-------------------------------+
```

---

## 3. Subsystem Deep Dive

### 3.1 POSIX Shell Engine (`shell/`)
- **Parser (`shell/parser.c`):** Tokenizes quotes, escapes, `$?` expansion, pipelines (`cmd1 | cmd2 | ...`), I/O redirections (`<`, `>`, `>>`, `2>`), and background `&`.
- **Executor & Job Control (`shell/executor.c`, `shell/jobs.c`):**
  - Spawns external pipeline stages with `fork()`, connects stages using `pipe()` + `dup2()`, assigns isolated process groups (`setpgid()`), and hands terminal control to foreground jobs via `tcsetpgrp()` while saving/restoring `termios` state (`jobs_restore_shell_tty()`).
  - Handles `SIGCHLD` and `SIGWINCH` via **async-signal-safe self-pipes**: signal handlers only `write()` 1 byte, and `poll()` safely drains `waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED)`.
- **Background Worker Multiplexer (`shell/bg_tasks.c`):** Forks `scan`, `clean`, and `demo clean` into background worker processes with two non-blocking pipes (human-readable report lines + child JSON event lines forwarded via `event_bus_forward_json_line()`), keeping the shell and TUI responsive.

### 3.2 User-Space Preemptive CPU Scheduler (`sched/`)
- **Zero-Race Dispatch (`sched/sched.c`):** Forked children invoke `raise(SIGSTOP)` prior to `execvp()`, guaranteeing they wait under scheduler control (`initial_stop_pending`) until dispatched via `SIGCONT`.
- **Quantum Preemption & Accounting:** Arms a monotonic `timerfd_create()` descriptor (`10–5000 ms`, default `100 ms`) registered in `poll()`. Each tick samples `/proc/<pid>/stat` (`utime + stime`) scaled by `sysconf(_SC_CLK_TCK)`.
- **Algorithms (`sched/policy.c`, `sched/policy.h`):**
  1. **Round Robin (`rr`):** FIFO queue rotation on every quantum tick.
  2. **Priority (`priority`, `priority_np`):** Lower integer = higher priority (`0..99`). Includes **starvation aging** (`HAVEN_AGING_INTERVAL_MS = 500 ms` improves waiting jobs' `effective_prio` by `1` per interval) plus `--non-preemptive` and `--no-aging` flags.
  3. **3-Level MLFQ (`mlfq`):** Levels `Q0..Q2` (`HAVEN_MLFQ_LEVELS = 3`) with slice multipliers `1x`, `2x`, `4x` base quantum, slice-exhaustion demotion, and a global anti-starvation boost every `HAVEN_MLFQ_BOOST_MS = 2000 ms`.
- **Live Controls:** `pause [pid]`, `resume [pid|all]`, `setprio <pid|lowest> <0-99>`, `kill <pid>`, and live algorithm switching (`policy_rebuild()`).

### 3.3 SmartClean Storage Analyzer (`clean/`)
- **Traversal & 3-Stage SHA-256 Deduplication (`clean/clean_scan.c`, `clean/sha256.c`):**
  1. Walks target directories with POSIX `nftw()`, capturing sizes, `mtime`/`atime`, age bands, and symlinks/hardlinks.
  2. **Stage 1:** Buckets candidates by exact byte size (unique sizes skip hashing).
  3. **Stage 2:** Hashes only the first **`4 KB` prefix** using an embedded C11 `SHA-256` engine.
  4. **Stage 3:** Computes the **full-file `SHA-256`** only when prefix hashes match.
- **OS Safety & Risk Scoring (`clean/clean_impact.c`, `clean/clean.c`):**
  - Hard-refuses `/` and protected system directories (`/bin`, `/sbin`, `/lib`, `/lib64`, `/usr`, `/etc`, `/boot`, `/dev`, `/proc`, `/sys`, `/var/lib`).
  - Indexes active processes via `/proc/*/fd` and `/proc/*/cwd` by `(st_dev, st_ino)` to mark open files `BLOCKED`.
  - Checks ELF headers (`0x7f ELF`), `#!` scripts, reverse symlinks, `crontab`/shell rc references, sensitive dotfiles (`.env`), package ownership, and TOCTOU pre-move `stat()`.
  - Scores candidates into **`SAFE`**, **`CAUTION`**, **`SENSITIVE`**, and **`BLOCKED`** tiers; only `SAFE` items are quarantined through `haven_quarantine_path()`.
- **Exact Scoring Formula (`0..100` clamped):**
  - `Base`: `Temp = 65`, `Cache = 60`, `Zero-byte = 55`, `Duplicate = 45`, `Stale = 30`
  - `+ Age Band`: `<1d: +0`, `1–6d: +10`, `1–4w: +20`, `1–6m: +30`, `>6m: +35`
  - `+ Location`: `/Downloads/`, `/tmp/`, `/.cache/`, `/__pycache__/` → `+5`; `/.ssh/`, `/.gnupg/`, `/.git/` → `-20`

### 3.4 Reversible Quarantine & Undo Engine (`undo/`)
- Intercepts `rm`, `mv`, and `smartclean --apply` so destructive deletes become reversible moves into `~/.haven/quarantine/` (or `$HAVEN_QUARANTINE_DIR`).
- Uses atomic O(1) `rename()` on the same filesystem with an `EXDEV` cross-mount copy-and-unlink fallback.
- Persists batch transaction records (`qid`, `batch_id`, `mode`, `uid`/`gid`, `size`, paths) flushed with **`fsync()`** for crash durability, plus collision-safe `restore`, `redo`, and retention `purge`.

### 3.5 Interactive `ncurses` TUI (`tui/`) & Web Dashboard (`dash/`)
- **`ncurses` TUI (`tui/tui.c`, `tui/tui_state.c`):** Event-driven state model rendering an **active-first** `Process queue` (`PID`, `NAME`, `PRI`, `STATE`, `CPU(ms)`, `WAIT(ms)`, `SW`, completed `AvgW`/`AvgT`), 30-second Gantt timeline (`#` = running, `.` = waiting), storage & quarantine bar, scrollable captured stdout/stderr pane, and an **`F3` choice menu** covering all 6 modules.
- **Web Dashboard (`dash/server.py`, `dash/static/`):** Pure Python 3 `ThreadingHTTPServer` connecting to `/tmp/haven.sock` and pushing real-time **Server-Sent Events (`/events`)**, plus `GET /api/state` and `POST /api/recheck` (probes socket availability and resyncs snapshots). Features:
  - **KPI Strip** (Active Scheduler, Wait/Turnaround Latency, Host Storage with capacity meter, Quarantine Vault)
  - **3 Live Graphs:** 60s Scheduler Throughput SVG (switches/sec & runnable queue depth), CPU vs. Wait stacked horizontal bar chart, SmartClean Risk Donut + Category bars
  - **All-Module Panels:** CPU Scheduler Queue, 30-Second CPU Gantt Timeline, Shell Engine & Job Control, SmartClean & Quarantine (with tier filters), Undo & Quarantine Vault Log, Live Event Stream, and Dark/Light theme toggle.

---

## 4. Quick Start & Command Reference

### Build & Run
```bash
git clone https://github.com/Base2Dev/haven-kernel.git
cd haven-kernel
./start.sh              # Builds binaries, starts Web Dashboard (:8080), opens browser & TUI
```
Manual launch options:
```bash
make                    # Build ./build/haven, tools (cpu_burn, io_burn, fake_events), and tests
./build/haven           # Launch Shell + TUI (or --plain for plain POSIX prompt)
make run-dash           # Start Web Dashboard at http://127.0.0.1:8080
```

### Key Interactive Commands
- **Menu & Showcase:** `F3` (`menu` / `setup`), `demo` (`demo all`), `demo shell`, `demo sched`, `demo clean`, `demo undo`, `demo cpu [ms]`, `demo io [rounds]`, `dash`
- **Scheduler & Processes:** `run [-p 0-99] <cmd...>`, `rr [ms]`, `prio [--non-preemptive] [--no-aging]`, `mlfq [ms]`, `pause [pid]`, `resume [pid|all]`, `setprio <pid|lowest> <0-99>`, `kill <pid>`, `queue`, `stats`
- **Storage & Recovery:** `scan [.|cache|downloads|tmp] [recent]`, `clean [.|cache|downloads|tmp] [recent]`, `rm [-r] <path>`, `mv <src> <dst>`, `trash`, `restore [id]`, `redo`, `purge [days]`

---

## 5. Verification & Test Suite Matrix

Run the entire verification suite cleanly or under **AddressSanitizer + UndefinedBehaviorSanitizer**:
```bash
make test-all
make clean && make test-all ASAN=1
```

| Target | Test Binary / Script | What It Verifies |
| :--- | :--- | :--- |
| `test-unit` | `build/test_unit_portable` | SHA-256 NIST vectors, chunked & staged hashing, policy aging/boost, JSON escaping |
| `test-sched` | `build/test_sched` | RR/Priority/MLFQ preemption, external `SIGTSTP`/`SIGCONT`, burst-spawn races, live `pause`/`resume`/`prio`/`kill` |
| `test-clean` | `build/test_clean` | OS protected root refusals, flag validation, PTY confirmation & timeout, TOCTOU guards |
| `test-integration` | `build/test_integration_smoke` | Integrated Dev A shell dispatch + Dev B scheduler & SmartClean flow |
| `test-shell-parser` | `build/test_shell_parser` | Multi-stage pipes, quotes, escapes, `<`/`>`/`>>`/`2>` redirections, `$?` expansion |
| `test-undo` | `build/test_undo` | `rm -r` / `undo` / `redo`, collision suffixes, `mv` reversibility, `smartclean --apply` -> `restore`, `SIGKILL` log durability |
| `test-tui` | `build/test_tui` | Event parsing, 30s Gantt timeline, scrollback, interactive `ncurses` PTY (`F3` menus, `SIGWINCH`, `tui off/on`, `exit`) |
| `test-dash` | `tests/test_dash.py` | JS syntax (`node --check`), `/api/state` 60s timeseries, static assets, `/events` SSE, `POST /api/recheck` diagnostics |

---

## 6. Frozen Inter-Module Contracts & IPC Schema

All cross-developer calls strictly use `include/module_api.h`, `include/haven_types.h`, and `include/events.h`:

- **Core Entry Points (`include/module_api.h`):**
  - Scheduler: `sched_init()`, `sched_on_timer_tick()`, `sched_on_proc_state_change(pid, wait_status)`, `sched_cmd_run(argc, argv)`, `sched_cmd_control(argc, argv)`, `sched_shutdown()`
  - SmartClean: `smartclean_cmd_main(argc, argv)`
  - Quarantine Bridge: `haven_quarantine_path(target_path, command_context, batch_id)`
- **Event Bus (`include/events.h`, `HAVEN_SOCK_PATH = "/tmp/haven.sock"`):** Every event is emitted as newline-delimited JSON with monotonic `"seq"` and timestamp `"t"`:
  - `type: "snapshot"` — Full current state pushed when a client connects (`algo`, `quantum_ms`, `switches`, `queue`, `jobs`, `storage`, averages).
  - `type: "sched"` — `dispatch`, `preempt`, `complete`, `boost`, `policy_change` (`pid`, `algo`, `queue`, `quantum_ms`, `cpu_ms`, `wait_ms`, `switches`).
  - `type: "proc"` — `spawn`, `stop`, `resume`, `prio`, `exit` (`pid`, `name`, `prio`, `state`, `cpu_ms`, `waiting_ms`, `turnaround_ms`).
  - `type: "clean"` — `scan_result`, `quarantined`, `skipped` (`path`, `category`, `bytes`, `age`, `age_band`, `score`, `tier`, `reason`).
  - `type: "fs"` — `quarantine`, `restore`, `move`, `undo_move`, `purge` (`path`, `bytes`, `qid`).
  - `type: "shell"` — `exec`, `builtin`, `job_stopped`, `job_continued`, `job_done` (`pgid`, `stages`, `bg`, `cmd`, `job_id`).
- **Web Dashboard HTTP/SSE API (`dash/server.py`):**
  - `GET /`, `/styles.css`, `/app.js` — Serves dashboard frontend (`Cache-Control: no-store`).
  - `GET /api/state` — Full JSON snapshot including `timeseries` (`60` rolling 1-second buckets).
  - `GET /events` — Server-Sent Events (`event: state`, `event: kernel`, `event: status`).
  - `POST /api/recheck` — Actively probes `/tmp/haven.sock`, forces reconnect/resync, and returns diagnostic JSON (`connected`, `probe_ok`, `sock_exists`, `is_socket`, `message`, `connected_for_s`, `last_event_age_s`).

---

## 7. Complete Repository File Inventory

| Path | Role |
| :--- | :--- |
| `include/haven_types.h`, `events.h`, `module_api.h` | Frozen data structures (`haven_job_info_t`, `HAVEN_MAX_JOBS = 64`), event types, module contracts |
| `shell/main.c` | Core `main()`, TTY initialization, `SIGCHLD`/`SIGWINCH` self-pipes, non-blocking `poll()` loop |
| `shell/parser.c`, `parser.h` | Lexer & parser for pipelines, redirections, quotes, escapes, `$?`, `&` |
| `shell/executor.c`, `executor.h` | Builtin dispatch + `fork()`/`pipe()`/`dup2()`/`execvp()` pipeline execution |
| `shell/jobs.c`, `jobs.h` | Process-group job table (`jobs`, `fg`, `bg`, `kill`), `tcsetpgrp`, `SIGCHLD` dispatcher |
| `shell/builtins.c`, `builtins.h` | Builtins, command history, simple aliases (`scan`, `clean`, `rr`, `prio`, `mlfq`, `pause`, `resume`, `setprio`), `demo`, `dash`, plain menu |
| `shell/bg_tasks.c`, `bg_tasks.h` | Asynchronous worker fork/pipe multiplexer for non-blocking `scan`, `clean`, `demo clean` |
| `shell/event_bus.c`, `event_bus.h` | Unix socket server (`/tmp/haven.sock`), snapshot hydration, `haven_emit_event()` & JSON escaping |
| `sched/sched.c`, `sched.h` | User-space scheduler, `timerfd`, `/proc/<pid>/stat` accounting, live `pause`/`resume`/`prio`/`kill` |
| `sched/policy.c`, `policy.h` | Queue policies: RR, Priority (`--non-preemptive`, `500 ms` aging), 3-level MLFQ (`2000 ms` boost) |
| `clean/clean.c`, `clean.h`, `clean_internal.h` | CLI parsing, sorting, reporting, double confirmation, TOCTOU check, quarantine integration |
| `clean/clean_scan.c`, `sha256.c`, `sha256.h` | `nftw()` traversal, OS root blocklist, size + `4 KB` prefix + full SHA-256 deduplication, scoring |
| `clean/clean_impact.c` | `/proc/*/fd` & `cwd` active file index, ELF/`#!` check, symlinks, crontab/`rc` refs, risk tiering |
| `undo/quarantine.c`, `undo_cmds.c`, `undo.h`, `undo_internal.h` | Atomic `rename()` + `EXDEV` quarantine engine, `fsync()` batch log, `rm`/`mv`/`undo`/`redo`/`purge` |
| `tui/tui.c`, `tui.h`, `tui_state.c`, `tui_state.h` | `ncurses` split-pane UI, active-first queue, 30s Gantt, storage bar, output capture, `F3` 8-section menu |
| `dash/server.py`, `dash/static/{index.html,styles.css,app.js}` | Python HTTP + SSE bridge, dual theme UI, 3 live telemetry charts, Shell/Clean/Vault/Event panels, Recheck |
| `tools/{cpu_burn.c,io_burn.c,fake_events.c}` | Configurable CPU/I/O workload generators and synthetic JSON socket streamer |
| `start.sh`, `Makefile` | One-command stack launcher (`--port`, `--no-browser`, `--build`, `--test`) & C11 `-MMD -MP` build system |
| `tests/*` | 8 automated test suites (`make test-all`) + `bench_sched.c` benchmark + `stubs.c` |
| `README.md`, `PROJECT_DOCUMENTATION.md`, `Haven-Kernel-Documentation.docx`, `presentation.html`, `haven-kernel-presentation.pptx` | Quick start, complete technical documentation (Markdown & Word), and 13-slide interactive/PowerPoint presentations |

# Haven Kernel

**Course:** Operating Systems | **Supervisor:** Furqan Ahmed Ghauri  
**Team Members:** Hunnya Sarfraz (`09-134252-021`) · Ahmad Jahangir (`09-134242-004`)  
**GitHub Repository (Public):** https://github.com/Base2Dev/haven-kernel  
**Default Branch:** `dev-b/sched-smartclean` | **Full Technical Report:** [PROJECT_DOCUMENTATION.md](PROJECT_DOCUMENTATION.md) | **Slides:** [presentation.html](presentation.html) / [haven-kernel-presentation.pptx](haven-kernel-presentation.pptx)

**Haven Kernel** is a C11 POSIX systems shell, user-space preemptive CPU scheduler, OS-safe storage analyzer (**SmartClean**), reversible quarantine/undo filesystem layer, interactive `ncurses` TUI, and real-time HTTP + SSE Web Telemetry Dashboard.

---

## Architecture Overview

Haven runs on a single-threaded, non-blocking `poll()` event loop that multiplexes terminal input, a self-pipe `SIGCHLD` reaper, a `timerfd` quantum timer, background worker pipes, and a Unix domain telemetry socket (`/tmp/haven.sock`):

```text
+-----------------------------------------------------------------------------+
|                         Haven Main poll() Event Loop                        |
|  STDIN / PTY   |   SIGCHLD Self-Pipe   |   timerfd   |   /tmp/haven.sock    |
+-------+--------+-----------+-----------+------+------+-----------+----------+
        |                    |                  |                  |
        v                    v                  v                  v
+---------------+   +-----------------+  +-------------+  +-------------------+
| Shell + TUI   |   | Job Control &   |  | User-Space  |  | Web Dashboard     |
| Parser, Pipes |   | Async BG Tasks  |  | Scheduler   |  | HTTP + SSE Bridge |
| Choice Menus  |   | (scan / clean)  |  | RR/PRIO/MLFQ|  | Live SVG Graphs   |
+-------+-------+   +--------+--------+  +-------------+  +-------------------+
        |                    |
        v                    v
+-------------------------------------+
| SmartClean & Reversible Quarantine  |
| Staged SHA-256, OS Guards, fsync    |
| ~/.haven/quarantine (undo / redo)   |
+-------------------------------------+
```

### Core Subsystems

| Directory | Subsystem | Key Capabilities |
| :--- | :--- | :--- |
| `shell/` | POSIX Shell, Job Control & Event Bus | Pipelines, redirections, process groups (`setpgid`, `tcsetpgrp`), self-pipe `SIGCHLD`, background worker multiplexer (`bg_tasks.c`), JSON event bus (`/tmp/haven.sock`) |
| `sched/` | User-Space Preemptive CPU Scheduler | `timerfd`-driven `SIGSTOP`/`SIGCONT` preemption, `/proc/<pid>/stat` CPU accounting, **Round Robin**, **Preemptive & Non-Preemptive Priority** (with starvation aging), **3-Level MLFQ** (`Q0..Q2` with periodic priority boost), live `pause`/`resume`/`setprio`/`kill` |
| `clean/` | SmartClean Storage Analyzer | Staged `4 KB` prefix + full SHA-256 duplicate detection, temp/cache/zero-byte/stale classification, OS-critical path protection (`/boot`, `/etc`, `/usr`, `/lib`, `/proc`, `/sys`, `/var`, etc.), `/proc/*/fd` open-file & executable/package safety checks, `SAFE` / `CAUTION` / `SENSITIVE` / `BLOCKED` risk tiers |
| `undo/` | Reversible Quarantine Engine | Atomic `rename()` + cross-filesystem fallback into `~/.haven/quarantine/`, durable `fsync` transaction log, batch `undo` / `redo`, collision-safe restoration, retention `purge` |
| `tui/` | Interactive `ncurses` TUI | Live split-pane `Process queue` (`PID`, `NAME`, `PRI`, `STATE`, `CPU(ms)`, `WAIT(ms)`, `SW`), 30-second Gantt timeline, storage & quarantine status bar, scrollable output log, `F3` choice-based setup & showcase menus |
| `dash/` | Live Web Telemetry Dashboard | Zero-dependency Python 3 HTTP + Server-Sent Events (`SSE`) server with 60-second rolling throughput graph, per-process CPU vs. Wait stacked bar chart, SmartClean risk donut & category bars, 30-second Gantt timeline, and dual Dark/Light themes |
| `tools/` | Workload & Telemetry Generators | `cpu_burn`, `io_burn`, and `fake_events` |

---

## Quick Start

### Fastest Way: One-Command Launcher

```bash
./start.sh
```

This builds `./build/haven` and the workload tools if needed, starts the Web Dashboard (`http://127.0.0.1:8080`), opens it in your browser, and launches the interactive Haven Shell + TUI (use `./start.sh --no-browser`, `--build`, `--test`, or `--port <N>` as needed).

### Manual Build & Launch

### 1. Build Everything

Requires `gcc` (C11), `libncurses-dev`, and `python3` on Linux (Ubuntu 22.04+ / WSL2):

```bash
make
```

This compiles `./build/haven`, workload binaries (`./build/cpu_burn`, `./build/io_burn`, `./build/fake_events`), and standalone test/benchmark binaries with `-std=c11 -Wall -Wextra -Werror`.

### 2. Launch Haven Shell + TUI

```bash
./build/haven
```

- Press **`F3`** (or run `menu` / `setup`) for the interactive choice-based menu.
- Press **`F1`** (or run `help`) for quick command reference.
- Press **`F2`** (or run `tui off` / `tui on`) to toggle between the `ncurses` TUI and plain POSIX prompt.
- Press **`Ctrl+L`** inside the TUI to force a full screen redraw.

### 3. Launch the Live Web Dashboard

In a second terminal:

```bash
make run-dash
# Or: python3 dash/server.py --host 127.0.0.1 --port 8080
```

Open **http://127.0.0.1:8080** in your browser, then run `demo` inside Haven to watch live scheduler context switches, time-series throughput graphs, CPU vs. Wait bars, Gantt slices, and SmartClean risk charts stream in real time.

---

## Command Reference

### Live Showcase & Choice Menu
- `menu` / `setup` (or `F3` in TUI) — Interactive choice-based menu covering **all 6 modules** (`Demo & Showcases`, `Shell Engine`, `SmartClean Scan`, `SmartClean Clean`, `Undo & Quarantine Vault`, `Live Process Controls`, `TUI & Web Dashboard`, `Scheduler Policy & Metrics`).
- `demo` / `demo all [ms]` — Switch to MLFQ, spawn 5 staggered CPU + I/O jobs (`6s–40s` by default), and run a safe sandboxed SmartClean + Quarantine showcase in the background.
- `demo shell` / `demo redir` — Showcase the Shell Engine live: multi-stage POSIX pipelines (`|`), file descriptor redirection (`>`, `>>`, `<`), and background job control (`&`, `jobs`, `SIGSTOP`, `bg`, `kill`).
- `demo sched [ms]` — Spawn 5 long CPU + I/O scheduled processes (optional base duration in ms, e.g. `demo sched 45000`).
- `demo clean` — Run an isolated sandboxed SmartClean + Quarantine batch in `/tmp`.
- `demo undo` — Showcase intercepted `mv`/`rm`, quarantine metadata listing (`trash`), and atomic `restore`.
- `demo cpu [ms]` / `demo io [rounds]` — Spawn a single CPU-bound (`30s` default) or I/O-bound (`~28s` default) job.
- `dash` — Check or automatically start the live Web Dashboard on `http://127.0.0.1:8080`.

### CPU Scheduler & Live Process Control
- `run [-p 0-99] <cmd> [args...]` — Launch a command under user-space scheduler control (lower number = higher priority).
- `rr [quantum_ms]` — Switch live to **Round Robin** (default `100 ms`, range `10..5000 ms`).
- `prio [--non-preemptive] [--no-aging]` — Switch live to **Priority** scheduling.
- `mlfq [base_quantum_ms]` — Switch live to **3-Level MLFQ** (`Q0..Q2` with `1x, 2x, 4x` quanta and periodic `2000 ms` starvation boost).
- `pause <pid>` / `resume <pid>` — Pause (`STOP`) or resume (`READY`) any scheduled job immediately.
- `setprio <pid> <0-99>` — Change a scheduled job's priority live (rebuilds ready queue and preempts if needed).
- `kill <pid>` — Terminate an active, queued, or paused job cleanly.
- `queue` (`sched show`) / `stats` (`sched stats`) — Inspect per-job queue state or aggregate turnaround/waiting/response metrics.

### SmartClean & Reversible Storage Recovery
- `scan [dir | cache | downloads | tmp] [recent]` — Non-blocking background dry-run analysis previewing reclaimable space and risk tiers.
- `clean [dir | cache | downloads | tmp] [recent]` — Safely quarantine `SAFE` junk files in the background while omitting OS-critical, open, sensitive, or package-managed files.
- `rm [-r] <path...>` / `mv <src> <dst>` — Reversible delete and move backed by `~/.haven/quarantine/`.
- `trash` (`undo --list`) — List quarantined items and batch IDs.
- `restore [id]` (`undo [id]`) / `redo` — Restore the latest batch (or a specific item/batch) or re-apply an undone action.
- `purge [days]` (`undo --purge`) — Permanently delete quarantined files to free disk blocks.

---

## Testing & Verification

Run the complete automated verification suite (portable unit tests, scheduler policy & signal tests, SmartClean OS-guard & TOCTOU PTY tests, integration smoke test, shell parser tests, quarantine/undo crash-durability tests, interactive `ncurses` PTY TUI tests, and Web Dashboard HTTP+SSE E2E tests):

```bash
make test-all
```

Run with **AddressSanitizer + UndefinedBehaviorSanitizer**:

```bash
make clean && make test-all ASAN=1
```

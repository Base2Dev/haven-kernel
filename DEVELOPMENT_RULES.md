# Haven Kernel â€” Multi-Laptop Development & Integration Rules

This document defines the strict architectural, coding, and Git workflow rules for developing **Haven Kernel** across two separate laptops and IDEs (e.g., VS Code, CLion, Vim). Adhering to these rules guarantees that both halves of the project compile independently and merge cleanly without breaking the main `poll()` event loop or causing linker/header conflicts.

---

## 1. Team Ownership & Directory Isolation

To eliminate merge conflicts, **never edit files outside your assigned directories** without a Pull Request (PR) review from the other developer.

### Developer A: Hunnya Sarfraz (Core Loop, Shell, Reversibility, TUI)
* **Owned Directories:**
  * `shell/` (Parser, executor, pipelines, job control, main `poll()` event loop)
  * `undo/` (Quarantine engine, atomic `rename()`, metadata log, `undo`/`redo` logic)
  * `tui/` (ncurses frontend rendering from events)
  * `Makefile` (Root build orchestration â€” changes require Dev B notification)
* **Primary Responsibilities:**
  * Owns `main()` and the single-threaded `poll()` event loop.
  * Exposes the C API in `undo/undo.h` so `smartclean` can quarantine files cleanly.
  * Routes `sched` and `smartclean` CLI commands from the shell parser to Developer B's entry-point functions.

### Developer B: Ahmad Jahangir (Scheduler, SmartClean, Web Dashboard)
* **Owned Directories:**
  * `sched/` (Round Robin, Priority, MLFQ policies, `timerfd` management, `/proc` stats)
  * `clean/` (`smartclean` traversal, staged hashing, risk tiering, double confirmation)
  * `dash/` (HTTP + SSE server reading `/tmp/haven.sock` and serving HTML/JS)
  * `tools/` (Fake event generator & CPU/IO test workloads)
* **Primary Responsibilities:**
  * Implements the scheduler and `smartclean` strictly as non-blocking or self-contained modules that hook into Dev A's shell and event bus.
  * Must use Dev A's `quarantine_file()` API when `smartclean --apply` executesâ€”never call `unlink()` directly.

### Shared / Frozen Zone (`include/`)
* **Rule:** Files in `include/` (`events.h`, `haven_types.h`, `module_api.h`) are **FROZEN after Week 1**.
* Any modification to `include/` requires **both developers** to approve a PR before merging to `main`.

---

## 2. Environment & IDE Standardization (Cross-Laptop Parity)

Because you are working on different laptops and IDEs, environment drift will break builds if not locked down.

1. **OS & Compiler Target:**
   * Ubuntu 22.04+ (Native or WSL2/VM).
   * Standard: **C11** (`-std=c11`).
   * Mandatory Compiler Flags (must pass with zero warnings):
     ```makefile
     CFLAGS = -std=c11 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -g
     ```
2. **IDE Formatting (`.clang-format`):**
   * Both IDEs **must** have "Format on Save" enabled using a shared `.clang-format` file in the root directory (LLVM or K&R style, 4-space indentation, 100-column limit). This prevents whitespace-only diffs in Git.
3. **Header Include Rules:**
   * Always include headers relative to the root `include/` folder (e.g., `#include "events.h"`), compiled with `-Iinclude`.
   * Every `.h` file **must** use `#pragma once` or standard `#ifndef HAVEN_<MODULE>_H` include guards.
   * **No Circular Dependencies:** `sched/` and `clean/` may include `undo/undo.h` and `include/*.h`, but `undo/` must **never** include `sched/` or `clean/`.

---

## 3. Strict Module Interface Contracts (API Boundaries)

To develop independently on separate laptops, each module interacts *only* through clean C function signatures defined in `include/module_api.h`.

### A. Shell $\leftrightarrow$ Scheduler Contract (`sched/sched.h`)
Developer A's main `poll()` loop owns the file descriptors. Developer B provides the `timerfd` and handlers:
```c
// Called once at shell startup; returns the timerfd to register in poll()
int sched_init(void);

// Called by poll() loop whenever the scheduler's timerfd becomes readable
void sched_on_timer_tick(void);

// Called by poll() loop when SIGCHLD self-pipe reports a managed PID exited/stopped
void sched_on_proc_state_change(pid_t pid, int wait_status);

// Called when user runs `run [-p <prio>] <cmd...>` or `sched <subcmd>`
int sched_cmd_run(int argc, char **argv);
int sched_cmd_control(int argc, char **argv);

// Cleanup on shell exit
void sched_shutdown(void);
```

### B. SmartClean $\leftrightarrow$ Quarantine/Undo Contract (`undo/undo.h`)
Developer B's `smartclean` must delegate all file removals to Developer A's quarantine engine so `undo` and `redo` work automatically on cleaned files:
```c
// Atomically moves target_path to ~/.haven/quarantine/, logs metadata, and emits an `fs` event.
// batch_id groups multiple files from a single smartclean run so `undo` reverses the whole batch.
// Returns 0 on success, -errno on failure.
int haven_quarantine_path(const char *target_path, const char *command_context, const char *batch_id);

// Entry points for shell builtins (Owned by Dev A)
int builtin_rm(int argc, char **argv);
int builtin_mv(int argc, char **argv);
int builtin_undo(int argc, char **argv);
int builtin_redo(int argc, char **argv);
```

### C. Shell $\leftrightarrow$ SmartClean Contract (`clean/clean.h`)
```c
// Entry point invoked when user types `smartclean [flags] [target_dir]`
// Note: Because double-confirmation requires interactive terminal input, Dev A temporarily
// restores canonical terminal mode before calling this, and re-enables TUI raw mode after.
int smartclean_cmd_main(int argc, char **argv);
```

---

## 4. Concurrency, Signals, and Event Bus Rules

Because Haven Kernel uses a **single-threaded `poll()` architecture**, violating signal or I/O rules in one module will crash the other developer's module.

1. **NO `sleep()` or Blocking Loops:**
   * Developer B's scheduler must **never** call `sleep()`, `usleep()`, or `nanosleep()`. All quantum timing must go through `timerfd_create()` hooked into Developer A's `poll()` loop.
2. **Signal Ownership:**
   * **Developer A owns all signal handlers** (`SIGCHLD`, `SIGINT`, `SIGTSTP`, `SIGWINCH`).
   * Developer B must **never** call `signal()` or `sigaction()` inside `sched/` or `clean/`.
   * Developer B is permitted to send `kill(pgid, SIGSTOP)` and `kill(pgid, SIGCONT)` to child process groups managed by the scheduler.
3. **JSON Event Bus (`include/events.h`):**
   * Neither module writes directly to `/tmp/haven.sock`.
   * Both developers emit events exclusively via the thread/signal-safe helper:
     ```c
     void haven_emit_event(const char *type, const char *action, const char *json_payload_fields);
     ```
   * This function automatically attaches `"t"` (timestamp) and `"seq"` (monotonic sequence ID) and broadcasts the JSON line to both the ncurses TUI and the Unix domain socket.

---

## 5. Independent Testing & Mocking Rules (Developing Without Waiting)

Neither developer should ever be blocked waiting for the other person to finish a feature.

* **Stub Library (`tests/stubs.c`):**
  * Maintain a `make standalone-sched` and `make standalone-shell` target in the `Makefile`.
  * When Developer B works on `sched/` or `clean/` on their laptop, they link against lightweight mock stubs for `haven_quarantine_path()` (which simply logs `"MOCK QUARANTINE: <path>"`) and `haven_emit_event()` (which prints JSON to `stderr`).
  * When Developer A works on `shell/` and `undo/`, they link against mock stubs for `sched_cmd_control()` and `smartclean_cmd_main()`.
* **Mandatory Pre-Merge Checks:**
  Before pushing any branch or opening a PR, the author must run:
  1. `make clean && make` (Zero warnings under `-Werror`).
  2. `valgrind --leak-check=full --error-exitcode=1 ./haven_test_suite` (Zero memory leaks or invalid reads).
  3. Confirm zero zombie processes remain (`ps aux | grep defunct`).

---

## 6. Git Branching & Integration Workflow

1. **Branch Naming:**
   * `main` â€” Always buildable, passes all integration tests. **Direct pushes to `main` are forbidden.**
   * `dev-a/<feature>` â€” e.g., `dev-a/shell-pipes`, `dev-a/undo-redo-log`
   * `dev-b/<feature>` â€” e.g., `dev-b/rr-scheduler`, `dev-b/smartclean-hash`
2. **Daily Sync Cadence:**
   * Pull `main` into your feature branch at the start of every coding session:
     ```bash
     git checkout dev-a/my-feature
     git pull origin main
     ```
   * Keep PRs small (under ~400 lines of diff) and merge every 2â€“3 days rather than waiting until Week 6.
3. **Integration Checkpoint Rule:**
   * Every Sunday evening, both developers merge their completed weekly milestones into `main` and run a joint 15-minute end-to-end test on one laptop to verify TUI + Dashboard + Shell + Scheduler + SmartClean synchronization.

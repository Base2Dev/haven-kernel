#ifndef HAVEN_TUI_STATE_H
#define HAVEN_TUI_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

/*
 * tui/tui_state.h — Event-Driven State Model for Haven Kernel TUI
 *
 * Responsibility:
 *   Maintains the UI's view of the scheduler, process queue, 30-second Gantt
 *   timeline, storage/quarantine counters, and output scrollback buffer.
 *   Per Proposal Section 6.5, after one-time initialization, this model is
 *   updated ONLY by incoming JSON events from `haven_emit_event()`.
 */

#define TUI_MAX_PROCS 32
#define TUI_GANTT_COLS 30
#define TUI_MAX_OUT_LINES 200

typedef struct {
    bool active;
    pid_t pid;
    char name[64];
    int prio;
    char state[16]; /* "RUN", "READY", "STOP", "DONE" */
    uint64_t cpu_ms;
    uint64_t waiting_ms;
    uint64_t turnaround_ms;
    uint64_t switches;
    char gantt[TUI_GANTT_COLS + 1]; /* 30-second timeline: '#' running, '.' waiting, ' ' empty */
} tui_proc_entry_t;

typedef struct {
    char algo[32];
    unsigned int quantum_ms;
    uint64_t switches;
    pid_t running_pid;

    tui_proc_entry_t procs[TUI_MAX_PROCS];
    size_t proc_count;
    time_t gantt_last_sec;

    int storage_used_pct;
    size_t quarantine_items;

    char *out_lines[TUI_MAX_OUT_LINES];
    size_t out_count;
    size_t out_scroll; /* 0 = pinned to bottom */

    bool dirty;
} tui_state_t;

/* Initializes state model with one-time initial values. */
void tui_state_init(tui_state_t *st);

/* Frees any heap-allocated output lines inside `st`. */
void tui_state_free(tui_state_t *st);

/* Seeds initial jobs/quarantine/disk usage once at TUI startup. */
void tui_state_seed_initial(tui_state_t *st);

/* Parses one newline-terminated JSON event line and updates `st`. */
void tui_state_apply_event(tui_state_t *st, const char *json_line);

/* Advances the 30-second Gantt timeline to `now_sec` based on current event-known states. */
void tui_state_advance_time(tui_state_t *st, time_t now_sec);

/* Appends captured command stdout/stderr text (splits on newlines) to the output buffer. */
void tui_state_append_output(tui_state_t *st, const char *text);

/* Adjusts scrollback offset (`delta` > 0 scrolls up into older output). */
void tui_state_scroll(tui_state_t *st, int delta);

#endif /* HAVEN_TUI_STATE_H */

#ifndef HAVEN_TUI_H
#define HAVEN_TUI_H

#include <stdbool.h>
#include <stddef.h>

/*
 * tui/tui.h — ncurses Terminal UI Frontend for Haven Kernel
 *
 * Responsibility:
 *   Renders the 4-panel Haven Kernel interface inside the terminal:
 *     1. Header bar: active scheduler algorithm, quantum, job counts
 *     2. Split middle pane: Process Queue (left) + 30-second Gantt chart (right)
 *     3. Storage bar: disk usage percentage + live Quarantine item count
 *     4. Command output scrollback & interactive `haven> ` prompt
 *
 *   Integrates non-blocking input into `shell/main.c`'s poll() loop, updates
 *   strictly from `haven_emit_event()` callbacks, handles SIGWINCH terminal
 *   resizes, and supports toggling between full TUI mode and plain mode.
 */

/* Initializes TUI state and registers event bus sink. Starts ncurses if `start_enabled`. */
void tui_init(bool start_enabled);

/* Shuts down ncurses (if active) and frees TUI state. */
void tui_shutdown(void);

/* Returns true if full ncurses TUI mode is currently active (not plain mode). */
bool tui_is_active(void);

/* Toggles between full ncurses TUI mode and plain shell mode. */
void tui_set_enabled(bool enabled);

/* Suspends ncurses cleanly before running interactive TTY / external foreground commands. */
void tui_suspend(void);

/* Resumes ncurses after a suspended command finishes; optionally waits for Enter. */
void tui_resume(bool wait_for_key);

/* Handles SIGWINCH terminal resize and forces a full redraw. */
void tui_on_resize(void);

/* Periodic/idle redraw hook (advances Gantt timeline if needed and repaints if dirty). */
void tui_tick_and_render(void);

/*
 * Reads all currently available non-blocking keystrokes from ncurses/stdin.
 * Returns:
 *   1  if the user pressed Enter (completed line written to `line_out`)
 *  -1  if the user pressed Ctrl+D on an empty line (EOF)
 *   0  if still editing (no complete line yet)
 */
int tui_poll_input(char *line_out, size_t line_sz);

/* Temporarily redirects stdout/stderr into a backing file to capture builtin output in TUI. */
bool tui_capture_begin(const char *echo_cmd);
void tui_capture_end(void);

/* Appends a single status/notice line directly to the TUI output pane. */
void tui_log_line(const char *line);

/* Opens the interactive choice-based setup menu overlay inside the TUI. */
void tui_open_menu(void);

#endif /* HAVEN_TUI_H */

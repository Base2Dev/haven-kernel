#ifndef HAVEN_SHELL_EVENT_BUS_H
#define HAVEN_SHELL_EVENT_BUS_H

#include "events.h"

/*
 * shell/event_bus.h — Core JSON Event Bus for Haven Kernel
 *
 * Responsibility:
 *   Implements the shared `haven_emit_event()` and `haven_json_escape()`
 *   contract declared in `include/events.h`. Every emitted event receives a
 *   real-time timestamp (`"t"`) and monotonic sequence number (`"seq"`), then
 *   is broadcast as newline-delimited JSON to:
 *     1. All connected Unix domain socket clients on /tmp/haven.sock (for dash/)
 *     2. An optional in-process listener callback (used later by tui/)
 *     3. Optional stderr mirror if HAVEN_EVENT_STDERR=1 is set in the environment
 */

typedef void (*haven_event_sink_fn)(const char *json_line, void *userdata);

/* Initializes /tmp/haven.sock listener. Returns listening fd (>= 0) or -1 on error. */
int event_bus_init(void);

/* Returns the listening Unix socket fd, or -1 if disabled/uninitialized. */
int event_bus_listen_fd(void);

/* Accepts pending client connections (called from poll() when listen_fd is readable). */
void event_bus_accept_pending(void);

/* Registers or clears an in-process event consumer (e.g., ncurses TUI). */
void event_bus_set_sink(haven_event_sink_fn fn, void *userdata);

/* Closes all client sockets, removes /tmp/haven.sock, and resets state. */
void event_bus_shutdown(void);

/* Redirects haven_emit_event() in a forked background worker child to `write_fd`. */
void event_bus_set_child_pipe(int write_fd);

/* Forwards a pre-formatted JSON event line from a background worker to TUI + socket clients. */
void event_bus_forward_json_line(const char *json_line);

#endif /* HAVEN_SHELL_EVENT_BUS_H */

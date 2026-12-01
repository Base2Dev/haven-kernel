#ifndef HAVEN_EVENTS_H
#define HAVEN_EVENTS_H

#include <stddef.h>

/* Event types defined by the Haven Kernel event contract */
#define HAVEN_EVT_SCHED "sched"
#define HAVEN_EVT_PROC "proc"
#define HAVEN_EVT_FS "fs"
#define HAVEN_EVT_CLEAN "clean"
#define HAVEN_EVT_SHELL "shell"
#define HAVEN_EVT_SNAPSHOT "snapshot"

/*
 * Thread/loop-safe event emitter implemented by the core shell/event bus (Dev A)
 * or mocked in tests/stubs.c for standalone module builds.
 *
 * Automatically attaches `"t"` (Unix timestamp in seconds with milliseconds)
 * and `"seq"` (monotonic sequence number), then writes a newline-delimited
 * JSON object to the TUI and /tmp/haven.sock.
 *
 * json_payload_fields must be valid JSON key-value pairs without outer braces
 * (e.g., "\"pid\":4121,\"algo\":\"rr\""), or NULL/"" for no extra fields.
 */
void haven_emit_event(const char *type, const char *action, const char *json_payload_fields);

/*
 * Escapes `src` for safe embedding inside a JSON string literal (without
 * surrounding quotes). Always NUL-terminates `dst` if `dst_sz > 0`.
 * Returns number of characters written (excluding NUL).
 */
size_t haven_json_escape(char *dst, size_t dst_sz, const char *src);

#endif /* HAVEN_EVENTS_H */

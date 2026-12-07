#ifndef HAVEN_SHELL_BUILTINS_H
#define HAVEN_SHELL_BUILTINS_H

#include <stdbool.h>
#include <stddef.h>

/*
 * shell/builtins.h — Shell Builtins & Module Command Router
 *
 * Responsibility:
 *   Identifies and executes all built-in shell commands (`cd`, `exit`, `jobs`,
 *   `fg`, `bg`, `kill`, `history`, `help`, `tui`), routes scheduler/smartclean
 *   commands (`run`, `sched`, `smartclean`) to Developer B's modules, and
 *   routes reversible file operations (`rm`, `mv`, `undo`, `redo`) to `undo/`.
 */

/* Returns true if `cmd_name` is a shell builtin handled internally. */
bool builtins_is_builtin(const char *cmd_name);

/*
 * Executes the builtin described by `argv[0..argc-1]`.
 * `last_status` is the previous command's exit status (used as default for `exit`).
 * Returns the exit code (0 on success, non-zero on error).
 */
int builtins_run(int argc, char **argv, int last_status);

/* Records an executed non-empty line in the in-memory history ring. */
void builtins_history_add(const char *line);

/* Read-only accessors for TUI Up/Down history navigation. */
size_t builtins_history_count(void);
const char *builtins_history_at(size_t idx);

/* Frees the history buffer on shell exit. */
void builtins_history_free(void);

/* Returns true if the `exit` builtin requested shell termination. */
bool builtins_should_exit(int *exit_code_out);

/* Formats the shell prompt showing the current working directory (e.g. "haven:~/test> "). */
void builtins_format_prompt(char *out, size_t out_sz);

/* Prints the concise TUI/shell quick-command reference. */
void builtins_print_help(void);

#endif /* HAVEN_SHELL_BUILTINS_H */

#ifndef HAVEN_SHELL_EXECUTOR_H
#define HAVEN_SHELL_EXECUTOR_H

#include <stdbool.h>
#include "shell/parser.h"

/*
 * shell/executor.h — Pipeline & Redirection Executor
 *
 * Responsibility:
 *   Takes a parsed `haven_pipeline_t` and executes it:
 *     - Single-command builtins run directly in the shell process (preserving
 *       any `<`, `>`, `>>`, `2>` redirections and restoring stdio afterwards).
 *     - External commands and multi-stage pipelines use `fork()`, `pipe()`,
 *       `dup2()`, `setpgid()`, and `execvp()`.
 *     - Foreground pipelines wait via `jobs_wait_foreground()` while background
 *       pipelines (`&`) return immediately to the prompt.
 */

/* Executes `pipeline`. Returns the resulting exit status (0..255). */
int executor_run(const haven_pipeline_t *pipeline, int last_status, bool interactive);

#endif /* HAVEN_SHELL_EXECUTOR_H */

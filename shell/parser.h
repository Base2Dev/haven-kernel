#ifndef HAVEN_SHELL_PARSER_H
#define HAVEN_SHELL_PARSER_H

#include <stdbool.h>
#include <stddef.h>

/*
 * shell/parser.h — Command Line Lexer & Parser for Haven Kernel
 *
 * Responsibility:
 *   Converts a raw command string typed by the user into a structured
 *   pipeline (`haven_pipeline_t`) without performing any OS side effects
 *   (no fork, no open, no signals).
 *
 * Supported syntax:
 *   - Quoting: single ('...') and double ("...") quotes
 *   - Escaping: backslash (\) outside quotes and inside double quotes
 *   - Variable expansion: $VAR, ${VAR}, $? (last exit code), $$ (shell PID)
 *   - Comments: unquoted '#' at the beginning of a word ignores rest of line
 *   - Pipelines: arbitrary-length cmd1 | cmd2 | cmd3 ...
 *   - Redirections: < (stdin), > (stdout trunc), >> (stdout append), 2> (stderr trunc)
 *   - Background execution: trailing '&'
 */

typedef enum {
    REDIR_NONE = 0,
    REDIR_IN,        /* < file  (redirect fd 0) */
    REDIR_OUT_TRUNC, /* > file  (redirect fd 1, truncate) */
    REDIR_OUT_APP,   /* >> file (redirect fd 1, append) */
    REDIR_ERR_TRUNC  /* 2> file (redirect fd 2, truncate) */
} haven_redir_type_t;

typedef struct {
    haven_redir_type_t type;
    char *path;
} haven_redir_t;

typedef struct {
    char **argv; /* NULL-terminated argument vector for execvp / builtins */
    int argc;
    int argv_cap;
    haven_redir_t *redirs;
    int redir_count;
    int redir_cap;
} haven_cmd_t;

typedef struct {
    haven_cmd_t *cmds; /* Ordered stages of the pipeline (cmds[0] | cmds[1] | ...) */
    int cmd_count;
    int cmd_cap;
    bool background; /* True if trailing '&' was given */
    char *raw_line;  /* Original input line (used for job table display) */
} haven_pipeline_t;

/*
 * Parses `line` into `out`.
 * `last_status` is used to expand `$?`.
 * Returns 0 on success (note: blank/comment lines yield out->cmd_count == 0),
 * or -1 on syntax/allocation error (with a human-readable message in errbuf).
 */
int parser_parse(const char *line, int last_status, haven_pipeline_t *out, char *errbuf,
                 size_t errsz);

/* Releases all heap memory owned by `pipeline` and zeroes the struct. */
void parser_free_pipeline(haven_pipeline_t *pipeline);

#endif /* HAVEN_SHELL_PARSER_H */

#include "shell/parser.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * shell/parser.c — Hand-written Single-Pass Shell Lexer & Pipeline Builder
 *
 * How it works:
 *   We walk the input line character-by-character while keeping track of the
 *   current quoting state (unquoted, single-quoted, double-quoted) and building
 *   each word inside a dynamically growing string buffer (`strbuf_t`).
 *   Operators (`|`, `<`, `>`, `>>`, `2>`, `&`) terminate any pending word and
 *   either attach a redirection to the current `haven_cmd_t`, start a new
 *   pipeline stage, or mark the pipeline as backgrounded.
 */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} strbuf_t;

static void set_err(char *errbuf, size_t errsz, const char *msg) {
    if (errbuf != NULL && errsz > 0) {
        snprintf(errbuf, errsz, "%s", msg);
    }
}

static bool sb_reserve(strbuf_t *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) {
        return true;
    }
    size_t new_cap = (sb->cap == 0) ? 64 : sb->cap;
    while (new_cap < sb->len + extra + 1) {
        new_cap *= 2;
    }
    char *tmp = realloc(sb->data, new_cap);
    if (tmp == NULL) {
        return false;
    }
    sb->data = tmp;
    sb->cap = new_cap;
    return true;
}

static bool sb_append_char(strbuf_t *sb, char c) {
    if (!sb_reserve(sb, 1)) {
        return false;
    }
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
    return true;
}

static bool sb_append_str(strbuf_t *sb, const char *s) {
    if (s == NULL) {
        return true;
    }
    size_t n = strlen(s);
    if (!sb_reserve(sb, n)) {
        return false;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return true;
}

static void sb_reset(strbuf_t *sb) {
    sb->len = 0;
    if (sb->data != NULL) {
        sb->data[0] = '\0';
    }
}

static void sb_free(strbuf_t *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static haven_cmd_t *pipeline_add_cmd(haven_pipeline_t *p) {
    if (p->cmd_count == p->cmd_cap) {
        int new_cap = (p->cmd_cap == 0) ? 4 : p->cmd_cap * 2;
        haven_cmd_t *tmp = realloc(p->cmds, (size_t)new_cap * sizeof(*tmp));
        if (tmp == NULL) {
            return NULL;
        }
        p->cmds = tmp;
        p->cmd_cap = new_cap;
    }
    haven_cmd_t *cmd = &p->cmds[p->cmd_count++];
    memset(cmd, 0, sizeof(*cmd));
    return cmd;
}

static bool cmd_add_arg(haven_cmd_t *cmd, const char *arg) {
    /* Always keep room for the trailing NULL pointer required by execvp() */
    if (cmd->argc + 1 >= cmd->argv_cap) {
        int new_cap = (cmd->argv_cap == 0) ? 8 : cmd->argv_cap * 2;
        char **tmp = realloc(cmd->argv, (size_t)new_cap * sizeof(*tmp));
        if (tmp == NULL) {
            return false;
        }
        cmd->argv = tmp;
        cmd->argv_cap = new_cap;
    }
    char *copy = strdup(arg);
    if (copy == NULL) {
        return false;
    }
    cmd->argv[cmd->argc++] = copy;
    cmd->argv[cmd->argc] = NULL;
    return true;
}

static bool cmd_add_redir(haven_cmd_t *cmd, haven_redir_type_t type, const char *path) {
    if (cmd->redir_count == cmd->redir_cap) {
        int new_cap = (cmd->redir_cap == 0) ? 4 : cmd->redir_cap * 2;
        haven_redir_t *tmp = realloc(cmd->redirs, (size_t)new_cap * sizeof(*tmp));
        if (tmp == NULL) {
            return false;
        }
        cmd->redirs = tmp;
        cmd->redir_cap = new_cap;
    }
    char *copy = strdup(path);
    if (copy == NULL) {
        return false;
    }
    cmd->redirs[cmd->redir_count].type = type;
    cmd->redirs[cmd->redir_count].path = copy;
    cmd->redir_count++;
    return true;
}

static bool is_ident_start(char c) {
    unsigned char u = (unsigned char)c;
    return isalpha(u) || c == '_';
}

static bool is_ident_char(char c) {
    unsigned char u = (unsigned char)c;
    return isalnum(u) || c == '_';
}

/*
 * Expands `$VAR`, `${VAR}`, `$?`, or `$$` starting at `line[*idx] == '$'`.
 * Advances `*idx` past the variable expression.
 */
static int expand_dollar(const char *line, size_t *idx, int last_status, strbuf_t *sb, char *errbuf,
                         size_t errsz) {
    size_t i = *idx + 1; /* skip '$' */

    if (line[i] == '?') {
        char num[32];
        snprintf(num, sizeof(num), "%d", last_status);
        if (!sb_append_str(sb, num)) {
            set_err(errbuf, errsz, "out of memory");
            return -1;
        }
        *idx = i + 1;
        return 0;
    }

    if (line[i] == '$') {
        char num[32];
        snprintf(num, sizeof(num), "%ld", (long)getpid());
        if (!sb_append_str(sb, num)) {
            set_err(errbuf, errsz, "out of memory");
            return -1;
        }
        *idx = i + 1;
        return 0;
    }

    if (line[i] == '{') {
        i++;
        size_t start = i;
        while (line[i] != '\0' && line[i] != '}') {
            if (!is_ident_char(line[i])) {
                set_err(errbuf, errsz, "syntax error: invalid variable name in ${...}");
                return -1;
            }
            i++;
        }
        if (line[i] != '}' || i == start) {
            set_err(errbuf, errsz, "syntax error: unterminated or empty ${...}");
            return -1;
        }
        size_t namelen = i - start;
        char *name = malloc(namelen + 1);
        if (name == NULL) {
            set_err(errbuf, errsz, "out of memory");
            return -1;
        }
        memcpy(name, line + start, namelen);
        name[namelen] = '\0';
        const char *val = getenv(name);
        free(name);
        if (val != NULL && !sb_append_str(sb, val)) {
            set_err(errbuf, errsz, "out of memory");
            return -1;
        }
        *idx = i + 1;
        return 0;
    }

    if (is_ident_start(line[i])) {
        size_t start = i;
        while (is_ident_char(line[i])) {
            i++;
        }
        size_t namelen = i - start;
        char *name = malloc(namelen + 1);
        if (name == NULL) {
            set_err(errbuf, errsz, "out of memory");
            return -1;
        }
        memcpy(name, line + start, namelen);
        name[namelen] = '\0';
        const char *val = getenv(name);
        free(name);
        if (val != NULL && !sb_append_str(sb, val)) {
            set_err(errbuf, errsz, "out of memory");
            return -1;
        }
        *idx = i;
        return 0;
    }

    /* Literal '$' (e.g., end of string or "$ " or "$100" when not ident) */
    if (!sb_append_char(sb, '$')) {
        set_err(errbuf, errsz, "out of memory");
        return -1;
    }
    *idx = i;
    return 0;
}

static bool commit_word(haven_cmd_t *cmd, strbuf_t *sb, haven_redir_type_t *pending_redir,
                        bool *has_word, bool *saw_quotes, char *errbuf, size_t errsz) {
    if (!*has_word) {
        return true;
    }
    const char *word = (sb->data != NULL) ? sb->data : "";
    if (*pending_redir != REDIR_NONE) {
        if (!cmd_add_redir(cmd, *pending_redir, word)) {
            set_err(errbuf, errsz, "out of memory");
            return false;
        }
        *pending_redir = REDIR_NONE;
    } else if (sb->len > 0 || *saw_quotes) {
        /* Unquoted empty expansion (e.g. $UNSET) produces no argv slot; "" keeps "" */
        if (!cmd_add_arg(cmd, word)) {
            set_err(errbuf, errsz, "out of memory");
            return false;
        }
    }
    sb_reset(sb);
    *has_word = false;
    *saw_quotes = false;
    return true;
}

int parser_parse(const char *line, int last_status, haven_pipeline_t *out, char *errbuf,
                 size_t errsz) {
    if (out == NULL || line == NULL) {
        set_err(errbuf, errsz, "invalid argument to parser_parse");
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (errbuf != NULL && errsz > 0) {
        errbuf[0] = '\0';
    }

    out->raw_line = strdup(line);
    if (out->raw_line == NULL) {
        set_err(errbuf, errsz, "out of memory");
        return -1;
    }
    /* Strip trailing newline from raw_line for cleaner job table display */
    size_t raw_len = strlen(out->raw_line);
    while (raw_len > 0 &&
           (out->raw_line[raw_len - 1] == '\n' || out->raw_line[raw_len - 1] == '\r')) {
        out->raw_line[--raw_len] = '\0';
    }

    strbuf_t sb = {0};
    haven_cmd_t *cur = pipeline_add_cmd(out);
    if (cur == NULL) {
        set_err(errbuf, errsz, "out of memory");
        parser_free_pipeline(out);
        return -1;
    }

    bool has_word = false;
    bool saw_quotes = false;
    haven_redir_type_t pending_redir = REDIR_NONE;
    size_t i = 0;

    while (line[i] != '\0') {
        char c = line[i];

        /* Unquoted whitespace terminates the current word */
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (!commit_word(cur, &sb, &pending_redir, &has_word, &saw_quotes, errbuf, errsz)) {
                goto fail;
            }
            i++;
            continue;
        }

        /* Unquoted '#' at start of a word begins a comment to end of line */
        if (c == '#' && !has_word) {
            break;
        }

        /* Check if a trailing '&' was followed by non-whitespace tokens */
        if (out->background) {
            set_err(errbuf, errsz, "syntax error: unexpected token after '&'");
            goto fail;
        }

        /* Handle redirection and pipeline operators when not mid-word (or flush word first) */
        if (c == '|') {
            if (!commit_word(cur, &sb, &pending_redir, &has_word, &saw_quotes, errbuf, errsz)) {
                goto fail;
            }
            if (pending_redir != REDIR_NONE) {
                set_err(errbuf, errsz, "syntax error: missing filename before '|'");
                goto fail;
            }
            if (cur->argc == 0 && cur->redir_count == 0) {
                set_err(errbuf, errsz, "syntax error: empty command before '|'");
                goto fail;
            }
            cur = pipeline_add_cmd(out);
            if (cur == NULL) {
                set_err(errbuf, errsz, "out of memory");
                goto fail;
            }
            i++;
            continue;
        }

        if (c == '&') {
            if (!commit_word(cur, &sb, &pending_redir, &has_word, &saw_quotes, errbuf, errsz)) {
                goto fail;
            }
            if (pending_redir != REDIR_NONE) {
                set_err(errbuf, errsz, "syntax error: missing filename before '&'");
                goto fail;
            }
            if (cur->argc == 0 && cur->redir_count == 0) {
                set_err(errbuf, errsz, "syntax error: empty command before '&'");
                goto fail;
            }
            out->background = true;
            i++;
            continue;
        }

        /* '2>' at a token boundary (e.g. `cmd 2>err.log`), NOT `echo2>out` */
        if (c == '2' && !has_word && line[i + 1] == '>') {
            if (pending_redir != REDIR_NONE) {
                set_err(errbuf, errsz, "syntax error: unexpected '2>'");
                goto fail;
            }
            pending_redir = REDIR_ERR_TRUNC;
            i += 2;
            continue;
        }

        if (c == '<' || c == '>') {
            if (!commit_word(cur, &sb, &pending_redir, &has_word, &saw_quotes, errbuf, errsz)) {
                goto fail;
            }
            if (pending_redir != REDIR_NONE) {
                set_err(errbuf, errsz, "syntax error: consecutive redirection operators");
                goto fail;
            }
            if (c == '<') {
                pending_redir = REDIR_IN;
                i++;
            } else if (line[i + 1] == '>') {
                pending_redir = REDIR_OUT_APP;
                i += 2;
            } else {
                pending_redir = REDIR_OUT_TRUNC;
                i++;
            }
            continue;
        }

        /* Single-quoted literal segment */
        if (c == '\'') {
            has_word = true;
            saw_quotes = true;
            i++;
            while (line[i] != '\0' && line[i] != '\'') {
                if (!sb_append_char(&sb, line[i])) {
                    set_err(errbuf, errsz, "out of memory");
                    goto fail;
                }
                i++;
            }
            if (line[i] != '\'') {
                set_err(errbuf, errsz, "syntax error: unterminated single quote");
                goto fail;
            }
            i++;
            continue;
        }

        /* Double-quoted segment (allows variable expansion and selective backslash escapes) */
        if (c == '"') {
            has_word = true;
            saw_quotes = true;
            i++;
            while (line[i] != '\0' && line[i] != '"') {
                if (line[i] == '\\') {
                    char next = line[i + 1];
                    if (next == '\0') {
                        set_err(errbuf, errsz, "syntax error: unterminated double quote");
                        goto fail;
                    }
                    if (next == '"' || next == '\\' || next == '$') {
                        if (!sb_append_char(&sb, next)) {
                            set_err(errbuf, errsz, "out of memory");
                            goto fail;
                        }
                        i += 2;
                    } else {
                        if (!sb_append_char(&sb, '\\') || !sb_append_char(&sb, next)) {
                            set_err(errbuf, errsz, "out of memory");
                            goto fail;
                        }
                        i += 2;
                    }
                } else if (line[i] == '$') {
                    if (expand_dollar(line, &i, last_status, &sb, errbuf, errsz) != 0) {
                        goto fail;
                    }
                } else {
                    if (!sb_append_char(&sb, line[i])) {
                        set_err(errbuf, errsz, "out of memory");
                        goto fail;
                    }
                    i++;
                }
            }
            if (line[i] != '"') {
                set_err(errbuf, errsz, "syntax error: unterminated double quote");
                goto fail;
            }
            i++;
            continue;
        }

        /* Unquoted backslash escape */
        if (c == '\\') {
            if (line[i + 1] == '\0') {
                set_err(errbuf, errsz, "syntax error: trailing backslash");
                goto fail;
            }
            has_word = true;
            saw_quotes = true; /* '\ ' or similar escaped chars stay even if empty isn't possible */
            if (!sb_append_char(&sb, line[i + 1])) {
                set_err(errbuf, errsz, "out of memory");
                goto fail;
            }
            i += 2;
            continue;
        }

        /* Unquoted variable expansion */
        if (c == '$') {
            has_word = true;
            if (expand_dollar(line, &i, last_status, &sb, errbuf, errsz) != 0) {
                goto fail;
            }
            continue;
        }

        /* Ordinary character */
        has_word = true;
        if (!sb_append_char(&sb, c)) {
            set_err(errbuf, errsz, "out of memory");
            goto fail;
        }
        i++;
    }

    if (!commit_word(cur, &sb, &pending_redir, &has_word, &saw_quotes, errbuf, errsz)) {
        goto fail;
    }

    if (pending_redir != REDIR_NONE) {
        set_err(errbuf, errsz, "syntax error: missing filename after redirection");
        goto fail;
    }

    /* Blank / comment-only line -> cmd_count == 0 (harmless no-op) */
    if (out->cmd_count == 1 && cur->argc == 0 && cur->redir_count == 0) {
        out->cmd_count = 0;
        sb_free(&sb);
        return 0;
    }

    /* Pipeline ending with '|' leaves an empty trailing stage */
    if (cur->argc == 0 && cur->redir_count == 0) {
        set_err(errbuf, errsz, "syntax error: trailing '|' with no command");
        goto fail;
    }

    /* Check every stage has a command if it has redirections */
    for (int s = 0; s < out->cmd_count; s++) {
        if (out->cmds[s].argc == 0) {
            set_err(errbuf, errsz, "syntax error: missing command name");
            goto fail;
        }
    }

    sb_free(&sb);
    return 0;

fail:
    sb_free(&sb);
    parser_free_pipeline(out);
    return -1;
}

void parser_free_pipeline(haven_pipeline_t *pipeline) {
    if (pipeline == NULL) {
        return;
    }
    for (int i = 0; i < pipeline->cmd_count; i++) {
        haven_cmd_t *cmd = &pipeline->cmds[i];
        for (int a = 0; a < cmd->argc; a++) {
            free(cmd->argv[a]);
        }
        free(cmd->argv);
        for (int r = 0; r < cmd->redir_count; r++) {
            free(cmd->redirs[r].path);
        }
        free(cmd->redirs);
    }
    free(pipeline->cmds);
    free(pipeline->raw_line);
    memset(pipeline, 0, sizeof(*pipeline));
}

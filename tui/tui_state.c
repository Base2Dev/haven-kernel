#include "tui/tui_state.h"
#include "sched/sched.h"
#include "undo/undo_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

/*
 * tui/tui_state.c — Pure Event-Driven State & Gantt Timeline Model
 */

static void gantt_shift_left(tui_proc_entry_t *p, int steps, char fill_ch) {
    if (steps <= 0) {
        return;
    }
    if (steps >= TUI_GANTT_COLS) {
        memset(p->gantt, fill_ch, TUI_GANTT_COLS);
        p->gantt[TUI_GANTT_COLS] = '\0';
        return;
    }
    memmove(p->gantt, p->gantt + steps, (size_t)(TUI_GANTT_COLS - steps));
    memset(p->gantt + (TUI_GANTT_COLS - steps), fill_ch, (size_t)steps);
    p->gantt[TUI_GANTT_COLS] = '\0';
}

void tui_state_init(tui_state_t *st) {
    memset(st, 0, sizeof(*st));
    snprintf(st->algo, sizeof(st->algo), "rr");
    st->quantum_ms = 100;
    st->gantt_last_sec = time(NULL);
    st->dirty = true;
}

void tui_state_free(tui_state_t *st) {
    if (st == NULL) {
        return;
    }
    for (size_t i = 0; i < st->out_count; i++) {
        free(st->out_lines[i]);
        st->out_lines[i] = NULL;
    }
    st->out_count = 0;
}

static tui_proc_entry_t *find_or_add_proc(tui_state_t *st, pid_t pid) {
    if (pid <= 0) {
        return NULL;
    }
    for (size_t i = 0; i < st->proc_count; i++) {
        if (st->procs[i].active && st->procs[i].pid == pid) {
            return &st->procs[i];
        }
    }
    size_t idx = 0;
    if (st->proc_count < TUI_MAX_PROCS) {
        idx = st->proc_count++;
    } else {
        /* Evict oldest DONE entry, or slot 0 if all active */
        idx = 0;
        for (size_t i = 0; i < st->proc_count; i++) {
            if (strcmp(st->procs[i].state, "DONE") == 0) {
                idx = i;
                break;
            }
        }
        if (idx + 1 < st->proc_count) {
            memmove(&st->procs[idx], &st->procs[idx + 1],
                    (st->proc_count - idx - 1) * sizeof(st->procs[0]));
        }
        idx = st->proc_count - 1;
    }

    tui_proc_entry_t *p = &st->procs[idx];
    memset(p, 0, sizeof(*p));
    p->active = true;
    p->pid = pid;
    snprintf(p->name, sizeof(p->name), "proc");
    snprintf(p->state, sizeof(p->state), "READY");
    memset(p->gantt, ' ', TUI_GANTT_COLS);
    p->gantt[TUI_GANTT_COLS] = '\0';
    return p;
}

static const char *map_proc_state(haven_proc_state_t s) {
    switch (s) {
    case HAVEN_PROC_RUNNING:
        return "RUN";
    case HAVEN_PROC_READY:
        return "READY";
    case HAVEN_PROC_STOPPED:
        return "STOP";
    case HAVEN_PROC_DONE:
    default:
        return "DONE";
    }
}

static void refresh_storage_pct(tui_state_t *st) {
    const char *home = getenv("HOME");
    const char *fs_path = (home != NULL && home[0] != '\0') ? home : ".";
    struct statvfs sv;
    if (statvfs(fs_path, &sv) == 0 && sv.f_blocks > 0) {
        uint64_t total = (uint64_t)sv.f_blocks;
        uint64_t avail = (uint64_t)sv.f_bavail;
        uint64_t used = (total >= avail) ? (total - avail) : 0;
        int pct = (int)((used * 100ULL) / total);
        if (pct != st->storage_used_pct) {
            st->storage_used_pct = pct;
            st->dirty = true;
        }
    }
}

void tui_state_seed_initial(tui_state_t *st) {
    /* One-time initial snapshot at startup; afterwards updates come strictly from events */
    haven_job_info_t jobs[HAVEN_MAX_JOBS];
    size_t n = sched_get_jobs(jobs, HAVEN_MAX_JOBS);
    for (size_t i = 0; i < n; i++) {
        tui_proc_entry_t *p = find_or_add_proc(st, jobs[i].pid);
        if (p != NULL) {
            snprintf(p->name, sizeof(p->name), "%.*s", (int)(sizeof(p->name) - 1), jobs[i].name);
            p->prio = jobs[i].priority;
            snprintf(p->state, sizeof(p->state), "%s", map_proc_state(jobs[i].state));
            p->cpu_ms = jobs[i].cpu_ms;
            p->waiting_ms = jobs[i].waiting_ms;
            p->turnaround_ms = jobs[i].turnaround_ms;
            p->switches = jobs[i].context_switches;
            if (jobs[i].state == HAVEN_PROC_RUNNING) {
                st->running_pid = jobs[i].pid;
            }
        }
    }

    char qdir[HAVEN_MAX_PATH];
    if (undo_ensure_quarantine_dir(qdir, sizeof(qdir)) == 0) {
        undo_log_t log;
        if (undo_log_load(qdir, &log) == 0) {
            size_t active = 0;
            for (size_t i = 0; i < log.count; i++) {
                if (log.items[i].op == UNDO_OP_QUARANTINE &&
                    log.items[i].state == UNDO_STATE_ACTIVE) {
                    active++;
                }
            }
            st->quarantine_items = active;
            undo_log_free(&log);
        }
    }

    refresh_storage_pct(st);
    st->dirty = true;
}

void tui_state_advance_time(tui_state_t *st, time_t now_sec) {
    if (now_sec <= st->gantt_last_sec) {
        return;
    }
    int delta = (int)(now_sec - st->gantt_last_sec);
    if (delta > TUI_GANTT_COLS) {
        delta = TUI_GANTT_COLS;
    }
    st->gantt_last_sec = now_sec;

    for (size_t i = 0; i < st->proc_count; i++) {
        tui_proc_entry_t *p = &st->procs[i];
        if (!p->active) {
            continue;
        }
        char fill = ' ';
        if (strcmp(p->state, "RUN") == 0) {
            fill = '#';
        } else if (strcmp(p->state, "READY") == 0 || strcmp(p->state, "STOP") == 0) {
            fill = '.';
        }
        gantt_shift_left(p, delta, fill);
    }
    refresh_storage_pct(st);
    st->dirty = true;
}

/* --- Minimal flat-JSON field extractors --- */

static const char *find_json_key(const char *json, const char *key) {
    char pat[96];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *pos = strstr(json, pat);
    if (pos == NULL) {
        return NULL;
    }
    pos += strlen(pat);
    while (*pos == ' ' || *pos == '\t') {
        pos++;
    }
    return pos;
}

static bool json_get_str(const char *json, const char *key, char *out, size_t out_sz) {
    const char *v = find_json_key(json, key);
    if (v == NULL || *v != '"') {
        return false;
    }
    v++;
    size_t pos = 0;
    while (*v != '\0' && *v != '"' && pos + 1 < out_sz) {
        if (*v == '\\' && v[1] != '\0') {
            v++;
            if (*v == 'n') {
                out[pos++] = ' ';
            } else if (*v == 't') {
                out[pos++] = ' ';
            } else {
                out[pos++] = *v;
            }
            v++;
        } else {
            out[pos++] = *v++;
        }
    }
    out[pos] = '\0';
    return true;
}

static bool json_get_long(const char *json, const char *key, long *out) {
    const char *v = find_json_key(json, key);
    if (v == NULL || (*v != '-' && !isdigit((unsigned char)*v))) {
        return false;
    }
    *out = strtol(v, NULL, 10);
    return true;
}

static bool json_get_u64(const char *json, const char *key, uint64_t *out) {
    const char *v = find_json_key(json, key);
    if (v == NULL || !isdigit((unsigned char)*v)) {
        return false;
    }
    *out = (uint64_t)strtoull(v, NULL, 10);
    return true;
}

static bool json_get_double(const char *json, const char *key, double *out) {
    const char *v = find_json_key(json, key);
    if (v == NULL || (*v != '-' && !isdigit((unsigned char)*v))) {
        return false;
    }
    *out = strtod(v, NULL);
    return true;
}

static void normalize_state_str(const char *raw, char *out, size_t out_sz) {
    if (strcmp(raw, "running") == 0) {
        snprintf(out, out_sz, "RUN");
    } else if (strcmp(raw, "ready") == 0) {
        snprintf(out, out_sz, "READY");
    } else if (strcmp(raw, "stopped") == 0) {
        snprintf(out, out_sz, "STOP");
    } else {
        snprintf(out, out_sz, "DONE");
    }
}

void tui_state_apply_event(tui_state_t *st, const char *json_line) {
    if (st == NULL || json_line == NULL) {
        return;
    }

    double t_sec = 0.0;
    if (json_get_double(json_line, "t", &t_sec) && t_sec > 0.0) {
        tui_state_advance_time(st, (time_t)t_sec);
    }

    char type[32] = {0};
    char action[32] = {0};
    if (!json_get_str(json_line, "type", type, sizeof(type)) ||
        !json_get_str(json_line, "action", action, sizeof(action))) {
        return;
    }

    if (strcmp(type, "sched") == 0) {
        char algo[32];
        if (json_get_str(json_line, "algo", algo, sizeof(algo))) {
            snprintf(st->algo, sizeof(st->algo), "%.*s", (int)(sizeof(st->algo) - 1), algo);
        }
        long qms = 0;
        if (json_get_long(json_line, "quantum_ms", &qms) && qms > 0) {
            st->quantum_ms = (unsigned int)qms;
        }
        uint64_t sw = 0;
        if (json_get_u64(json_line, "switches", &sw) && sw > st->switches) {
            st->switches = sw;
        }

        long pid_l = 0;
        if (json_get_long(json_line, "pid", &pid_l) && pid_l > 0) {
            tui_proc_entry_t *p = find_or_add_proc(st, (pid_t)pid_l);
            if (p != NULL) {
                uint64_t cpu_ms = 0;
                if (json_get_u64(json_line, "cpu_ms", &cpu_ms)) {
                    p->cpu_ms = cpu_ms;
                }
                uint64_t wait_ms = 0;
                if (json_get_u64(json_line, "wait_ms", &wait_ms)) {
                    p->waiting_ms = wait_ms;
                }
                if (strcmp(action, "dispatch") == 0) {
                    /* Mark previous running proc as READY unless it already completed */
                    if (st->running_pid > 0 && st->running_pid != p->pid) {
                        tui_proc_entry_t *prev = find_or_add_proc(st, st->running_pid);
                        if (prev != NULL && strcmp(prev->state, "RUN") == 0) {
                            snprintf(prev->state, sizeof(prev->state), "READY");
                        }
                    }
                    snprintf(p->state, sizeof(p->state), "RUN");
                    st->running_pid = p->pid;
                    p->switches++;
                    p->gantt[TUI_GANTT_COLS - 1] = '#';
                } else if (strcmp(action, "preempt") == 0) {
                    snprintf(p->state, sizeof(p->state), "READY");
                    if (st->running_pid == p->pid) {
                        st->running_pid = 0;
                    }
                    if (p->gantt[TUI_GANTT_COLS - 1] == ' ') {
                        p->gantt[TUI_GANTT_COLS - 1] = '.';
                    }
                } else if (strcmp(action, "complete") == 0) {
                    snprintf(p->state, sizeof(p->state), "DONE");
                    if (st->running_pid == p->pid) {
                        st->running_pid = 0;
                    }
                }
            }
        }
        st->dirty = true;
        return;
    }

    if (strcmp(type, "proc") == 0) {
        long pid_l = 0;
        if (json_get_long(json_line, "pid", &pid_l) && pid_l > 0) {
            tui_proc_entry_t *p = find_or_add_proc(st, (pid_t)pid_l);
            if (p != NULL) {
                char name[64];
                if (json_get_str(json_line, "name", name, sizeof(name))) {
                    snprintf(p->name, sizeof(p->name), "%.*s", (int)(sizeof(p->name) - 1), name);
                }
                long prio = 0;
                if (json_get_long(json_line, "prio", &prio)) {
                    p->prio = (int)prio;
                }
                char raw_st[32];
                if (json_get_str(json_line, "state", raw_st, sizeof(raw_st))) {
                    normalize_state_str(raw_st, p->state, sizeof(p->state));
                }
                uint64_t val = 0;
                if (json_get_u64(json_line, "cpu_ms", &val)) {
                    p->cpu_ms = val;
                }
                if (json_get_u64(json_line, "waiting_ms", &val)) {
                    p->waiting_ms = val;
                }
                if (json_get_u64(json_line, "turnaround_ms", &val)) {
                    p->turnaround_ms = val;
                }
                if (strcmp(action, "spawn") == 0) {
                    p->gantt[TUI_GANTT_COLS - 1] = '.';
                } else if (strcmp(action, "exit") == 0) {
                    snprintf(p->state, sizeof(p->state), "DONE");
                    if (st->running_pid == p->pid) {
                        st->running_pid = 0;
                    }
                } else if (strcmp(action, "stop") == 0) {
                    snprintf(p->state, sizeof(p->state), "STOP");
                    if (st->running_pid == p->pid) {
                        st->running_pid = 0;
                    }
                }
            }
        }
        st->dirty = true;
        return;
    }

    if (strcmp(type, "fs") == 0) {
        if (strcmp(action, "quarantine") == 0) {
            st->quarantine_items++;
        } else if (strcmp(action, "restore") == 0 || strcmp(action, "purge") == 0) {
            if (st->quarantine_items > 0) {
                st->quarantine_items--;
            }
        }
        refresh_storage_pct(st);
        st->dirty = true;
    }
}

static void push_single_line(tui_state_t *st, const char *line) {
    char *copy = strdup(line);
    if (copy == NULL) {
        return;
    }
    if (st->out_count < TUI_MAX_OUT_LINES) {
        st->out_lines[st->out_count++] = copy;
    } else {
        free(st->out_lines[0]);
        memmove(&st->out_lines[0], &st->out_lines[1], (TUI_MAX_OUT_LINES - 1) * sizeof(char *));
        st->out_lines[TUI_MAX_OUT_LINES - 1] = copy;
    }
    st->out_scroll = 0;
    st->dirty = true;
}

void tui_state_append_output(tui_state_t *st, const char *text) {
    if (st == NULL || text == NULL || text[0] == '\0') {
        return;
    }
    const char *start = text;
    for (const char *p = text;; p++) {
        if (*p == '\n' || *p == '\0') {
            size_t len = (size_t)(p - start);
            /* Skip trailing empty split after final '\n' */
            if (*p == '\0' && len == 0) {
                break;
            }
            char *line = malloc(len + 1);
            if (line != NULL) {
                memcpy(line, start, len);
                line[len] = '\0';
                /* Strip '\r' if present */
                if (len > 0 && line[len - 1] == '\r') {
                    line[len - 1] = '\0';
                }
                push_single_line(st, line);
                free(line);
            }
            if (*p == '\0') {
                break;
            }
            start = p + 1;
        }
    }
}

void tui_state_scroll(tui_state_t *st, int delta) {
    if (st == NULL || st->out_count == 0) {
        return;
    }
    long next = (long)st->out_scroll + delta;
    if (next < 0) {
        next = 0;
    }
    if ((size_t)next >= st->out_count) {
        next = (long)st->out_count - 1;
    }
    st->out_scroll = (size_t)next;
    st->dirty = true;
}

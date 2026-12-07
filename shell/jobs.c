#include "shell/jobs.h"
#include "shell/bg_tasks.h"
#include "shell/event_bus.h"
#include "sched/sched.h"
#include "tui/tui.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * shell/jobs.c — Job Control & Self-Pipe SIGCHLD Dispatcher
 *
 * OS concepts demonstrated:
 *   - Process groups (one pgid per pipeline so Ctrl+C / Ctrl+Z / fg / bg
 *     control every stage of `cmd1 | cmd2 | cmd3` as a single unit).
 *   - Terminal foreground handoff (`tcsetpgrp`) and saved `termios` state.
 *   - Safe asynchronous child reaping using the SIGCHLD self-pipe inside poll().
 */

typedef struct {
    shell_job_t slots[HAVEN_MAX_SHELL_JOBS];
    int sigchld_read_fd;
    int sched_timer_fd;
    int tty_fd;
    pid_t shell_pgid;
    bool interactive;
    bool has_shell_tmodes;
    struct termios shell_tmodes;
    int next_job_id;
} jobs_ctx_t;

static jobs_ctx_t g_jobs = {
    .sigchld_read_fd = -1,
    .sched_timer_fd = -1,
    .tty_fd = -1,
    .shell_pgid = 0,
    .interactive = false,
    .has_shell_tmodes = false,
    .next_job_id = 1,
};

void jobs_init(int sigchld_read_fd, int sched_timer_fd, int tty_fd, pid_t shell_pgid,
               bool interactive) {
    memset(&g_jobs, 0, sizeof(g_jobs));
    g_jobs.sigchld_read_fd = sigchld_read_fd;
    g_jobs.sched_timer_fd = sched_timer_fd;
    g_jobs.tty_fd = tty_fd;
    g_jobs.shell_pgid = shell_pgid;
    g_jobs.interactive = interactive;
    g_jobs.next_job_id = 1;
    if (interactive && tty_fd >= 0) {
        if (tcgetattr(tty_fd, &g_jobs.shell_tmodes) == 0) {
            g_jobs.has_shell_tmodes = true;
        }
    }
}

void jobs_restore_shell_tty(void) {
    if (!g_jobs.interactive || g_jobs.tty_fd < 0) {
        return;
    }
    (void)tcsetpgrp(g_jobs.tty_fd, g_jobs.shell_pgid);
    if (g_jobs.has_shell_tmodes) {
        (void)tcsetattr(g_jobs.tty_fd, TCSADRAIN, &g_jobs.shell_tmodes);
    }
}

static shell_job_t *find_slot_by_id(int id) {
    for (int i = 0; i < HAVEN_MAX_SHELL_JOBS; i++) {
        if (g_jobs.slots[i].state != JOB_FREE && g_jobs.slots[i].id == id) {
            return &g_jobs.slots[i];
        }
    }
    return NULL;
}

static void recompute_next_job_id(void) {
    int max_id = 0;
    for (int i = 0; i < HAVEN_MAX_SHELL_JOBS; i++) {
        if (g_jobs.slots[i].state != JOB_FREE && g_jobs.slots[i].id > max_id) {
            max_id = g_jobs.slots[i].id;
        }
    }
    g_jobs.next_job_id = max_id + 1;
}

static void free_job_slot(shell_job_t *j) {
    memset(j, 0, sizeof(*j));
    j->state = JOB_FREE;
    recompute_next_job_id();
}

int jobs_add(pid_t pgid, const pid_t *pids, int proc_count, const char *cmdline, bool foreground) {
    if (pids == NULL || proc_count <= 0 || proc_count > HAVEN_MAX_JOB_PROCS) {
        return -1;
    }
    int free_idx = -1;
    for (int i = 0; i < HAVEN_MAX_SHELL_JOBS; i++) {
        if (g_jobs.slots[i].state == JOB_FREE) {
            free_idx = i;
            break;
        }
    }
    if (free_idx < 0) {
        return -1;
    }

    shell_job_t *j = &g_jobs.slots[free_idx];
    memset(j, 0, sizeof(*j));
    j->id = g_jobs.next_job_id++;
    j->pgid = pgid;
    j->proc_count = proc_count;
    j->remaining = proc_count;
    j->foreground = foreground;
    j->notified = false;
    j->state = JOB_RUNNING;
    for (int i = 0; i < proc_count; i++) {
        j->pids[i] = pids[i];
    }
    if (cmdline != NULL) {
        snprintf(j->cmdline, sizeof(j->cmdline), "%.*s", (int)(sizeof(j->cmdline) - 1), cmdline);
    }
    return j->id;
}

static const char *state_label(shell_job_state_t st) {
    switch (st) {
    case JOB_RUNNING:
        return "Running";
    case JOB_STOPPED:
        return "Stopped";
    case JOB_DONE:
        return "Done";
    default:
        return "Unknown";
    }
}

static bool all_alive_procs_stopped(const shell_job_t *j) {
    int alive = 0;
    for (int i = 0; i < j->proc_count; i++) {
        if (!j->proc_done[i]) {
            alive++;
            if (!j->proc_stopped[i]) {
                return false;
            }
        }
    }
    return alive > 0;
}

static void emit_shell_job_event(const char *action, const shell_job_t *j) {
    char esc_cmd[512];
    char payload[768];
    haven_json_escape(esc_cmd, sizeof(esc_cmd), j->cmdline);
    snprintf(payload, sizeof(payload), "\"job_id\":%d,\"pgid\":%d,\"cmd\":\"%s\",\"fg\":%s", j->id,
             (int)j->pgid, esc_cmd, j->foreground ? "true" : "false");
    haven_emit_event(HAVEN_EVT_SHELL, action, payload);
}

/* Returns true if `pid` belonged to a shell job, false if caller should check sched/. */
static bool handle_shell_proc_change(pid_t pid, int status) {
    for (int i = 0; i < HAVEN_MAX_SHELL_JOBS; i++) {
        shell_job_t *j = &g_jobs.slots[i];
        if (j->state == JOB_FREE) {
            continue;
        }
        for (int p = 0; p < j->proc_count; p++) {
            if (j->pids[p] != pid) {
                continue;
            }

            if (WIFEXITED(status) || WIFSIGNALED(status)) {
                j->proc_done[p] = true;
                j->proc_stopped[p] = false;
                if (p == j->proc_count - 1) {
                    j->last_status = status;
                }
                if (j->remaining > 0) {
                    j->remaining--;
                }
                if (j->remaining == 0) {
                    j->state = JOB_DONE;
                    j->notified = false;
                    emit_shell_job_event("job_done", j);
                }
            } else if (WIFSTOPPED(status)) {
                j->proc_stopped[p] = true;
                if (all_alive_procs_stopped(j) && j->state != JOB_STOPPED) {
                    j->state = JOB_STOPPED;
                    j->notified = false;
                    emit_shell_job_event("job_stopped", j);
                }
            } else if (WIFCONTINUED(status)) {
                j->proc_stopped[p] = false;
                if (j->state == JOB_STOPPED) {
                    j->state = JOB_RUNNING;
                    j->notified = true;
                    emit_shell_job_event("job_continued", j);
                }
            }
            return true;
        }
    }
    return false;
}

void jobs_drain_sigchld(void) {
    if (g_jobs.sigchld_read_fd >= 0) {
        char buf[64];
        while (read(g_jobs.sigchld_read_fd, buf, sizeof(buf)) > 0) {
        }
    }

    for (;;) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED);
        if (pid <= 0) {
            break;
        }
        if (!handle_shell_proc_change(pid, status) && !bg_tasks_on_pid_exit(pid, status)) {
            sched_on_proc_state_change(pid, status);
        }
    }
}

static int status_to_exit_code(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    if (WIFSTOPPED(status)) {
        return 128 + WSTOPSIG(status);
    }
    return 1;
}

int jobs_wait_foreground(int job_id) {
    shell_job_t *j = find_slot_by_id(job_id);
    if (j == NULL) {
        return 1;
    }
    j->foreground = true;

    if (g_jobs.interactive && g_jobs.tty_fd >= 0) {
        if (j->has_tmodes) {
            (void)tcsetattr(g_jobs.tty_fd, TCSADRAIN, &j->tmodes);
        }
        (void)tcsetpgrp(g_jobs.tty_fd, j->pgid);
    }

    /*
     * Poll SIGCHLD pipe + scheduler timerfd + event bus socket so background
     * scheduled jobs keep getting preempted/dispatched while a foreground
     * command runs.
     */
    while (j->state == JOB_RUNNING) {
        struct pollfd pfds[3];
        nfds_t nfds = 0;

        int sig_idx = -1, tmr_idx = -1, bus_idx = -1;
        if (g_jobs.sigchld_read_fd >= 0) {
            sig_idx = (int)nfds;
            pfds[nfds].fd = g_jobs.sigchld_read_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (g_jobs.sched_timer_fd >= 0) {
            tmr_idx = (int)nfds;
            pfds[nfds].fd = g_jobs.sched_timer_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        int bus_fd = event_bus_listen_fd();
        if (bus_fd >= 0) {
            bus_idx = (int)nfds;
            pfds[nfds].fd = bus_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int rc = poll(pfds, nfds, 100);
        if (rc < 0 && errno == EINTR) {
            jobs_drain_sigchld();
            continue;
        }
        if (sig_idx >= 0 && (pfds[sig_idx].revents & POLLIN) != 0) {
            jobs_drain_sigchld();
        } else {
            /* Catch races where SIGCHLD arrived right before poll() */
            jobs_drain_sigchld();
        }
        if (tmr_idx >= 0 && (pfds[tmr_idx].revents & POLLIN) != 0) {
            sched_on_timer_tick();
        }
        if (bus_idx >= 0 && (pfds[bus_idx].revents & POLLIN) != 0) {
            event_bus_accept_pending();
        }
    }

    int exit_code = status_to_exit_code(j->last_status);

    if (j->state == JOB_STOPPED) {
        if (g_jobs.interactive && g_jobs.tty_fd >= 0) {
            if (tcgetattr(g_jobs.tty_fd, &j->tmodes) == 0) {
                j->has_tmodes = true;
            }
        }
        jobs_restore_shell_tty();
        j->foreground = false;
        j->notified = true;
        printf("\n[%d]+  Stopped\t\t%s\n", j->id, j->cmdline);
        fflush(stdout);
        return 128 + SIGTSTP;
    }

    /* JOB_DONE */
    if (g_jobs.interactive && WIFSIGNALED(j->last_status) && WTERMSIG(j->last_status) == SIGINT) {
        printf("\n");
    }
    jobs_restore_shell_tty();
    free_job_slot(j);
    return exit_code;
}

bool jobs_notify_and_reap(void) {
    bool printed = false;
    for (int i = 0; i < HAVEN_MAX_SHELL_JOBS; i++) {
        shell_job_t *j = &g_jobs.slots[i];
        if (j->state == JOB_FREE) {
            continue;
        }
        if (j->state == JOB_DONE) {
            if (!j->foreground && !j->notified) {
                if (tui_is_active()) {
                    char note[320];
                    snprintf(note, sizeof(note), "[%d]  %s  %s", j->id, state_label(j->state),
                             j->cmdline);
                    tui_log_line(note);
                } else {
                    if (g_jobs.interactive && !printed) {
                        printf("\n");
                    }
                    printf("[%d]  %s\t\t%s\n", j->id, state_label(j->state), j->cmdline);
                    printed = true;
                }
            }
            free_job_slot(j);
        } else if (j->state == JOB_STOPPED && !j->notified) {
            if (tui_is_active()) {
                char note[320];
                snprintf(note, sizeof(note), "[%d]  %s  %s", j->id, state_label(j->state),
                         j->cmdline);
                tui_log_line(note);
            } else {
                if (g_jobs.interactive && !printed) {
                    printf("\n");
                }
                printf("[%d]  %s\t\t%s\n", j->id, state_label(j->state), j->cmdline);
                printed = true;
            }
            j->notified = true;
        }
    }
    if (printed) {
        fflush(stdout);
    }
    return printed;
}

void jobs_print_all(void) {
    for (int i = 0; i < HAVEN_MAX_SHELL_JOBS; i++) {
        shell_job_t *j = &g_jobs.slots[i];
        if (j->state == JOB_FREE) {
            continue;
        }
        printf("[%d]  %-10s (pgid=%d)\t%s\n", j->id, state_label(j->state), (int)j->pgid,
               j->cmdline);
    }
}

static shell_job_t *resolve_job_spec(const char *spec) {
    if (spec == NULL || spec[0] == '\0') {
        /* Pick the highest job ID currently active/stopped */
        shell_job_t *best = NULL;
        for (int i = 0; i < HAVEN_MAX_SHELL_JOBS; i++) {
            shell_job_t *j = &g_jobs.slots[i];
            if (j->state == JOB_RUNNING || j->state == JOB_STOPPED) {
                if (best == NULL || j->id > best->id) {
                    best = j;
                }
            }
        }
        return best;
    }

    const char *p = (spec[0] == '%') ? spec + 1 : spec;
    char *endp = NULL;
    long id = strtol(p, &endp, 10);
    if (p[0] == '\0' || *endp != '\0' || id <= 0) {
        return NULL;
    }
    shell_job_t *j = find_slot_by_id((int)id);
    if (j != NULL && (j->state == JOB_RUNNING || j->state == JOB_STOPPED)) {
        return j;
    }
    return NULL;
}

int jobs_bring_foreground(const char *spec) {
    shell_job_t *j = resolve_job_spec(spec);
    if (j == NULL) {
        fprintf(stderr, "fg: %s: no such job\n", (spec != NULL) ? spec : "current");
        return 1;
    }
    printf("%s\n", j->cmdline);
    fflush(stdout);

    if (j->state == JOB_STOPPED) {
        for (int i = 0; i < j->proc_count; i++) {
            j->proc_stopped[i] = false;
        }
        j->state = JOB_RUNNING;
        if (kill(-j->pgid, SIGCONT) != 0) {
            perror("fg: SIGCONT");
            return 1;
        }
    }
    return jobs_wait_foreground(j->id);
}

int jobs_continue_background(const char *spec) {
    shell_job_t *j = resolve_job_spec(spec);
    if (j == NULL) {
        fprintf(stderr, "bg: %s: no such job\n", (spec != NULL) ? spec : "current");
        return 1;
    }
    j->foreground = false;
    if (j->state == JOB_STOPPED) {
        for (int i = 0; i < j->proc_count; i++) {
            j->proc_stopped[i] = false;
        }
        j->state = JOB_RUNNING;
        j->notified = true;
        if (kill(-j->pgid, SIGCONT) != 0) {
            perror("bg: SIGCONT");
            return 1;
        }
    }
    printf("[%d] %s &\n", j->id, j->cmdline);
    return 0;
}

int jobs_send_signal(const char *target, int sig) {
    if (target == NULL || target[0] == '\0') {
        return -1;
    }
    if (target[0] == '%') {
        shell_job_t *j = resolve_job_spec(target);
        if (j == NULL) {
            fprintf(stderr, "kill: %s: no such job\n", target);
            return -1;
        }
        if (sig == SIGCONT && j->state == JOB_STOPPED) {
            for (int i = 0; i < j->proc_count; i++) {
                j->proc_stopped[i] = false;
            }
            j->state = JOB_RUNNING;
        }
        if (kill(-j->pgid, sig) != 0) {
            perror("kill");
            return -1;
        }
        return 0;
    }

    char *endp = NULL;
    long pid = strtol(target, &endp, 10);
    if (target[0] == '\0' || *endp != '\0') {
        fprintf(stderr, "kill: invalid pid '%s'\n", target);
        return -1;
    }
    if (kill((pid_t)pid, sig) != 0) {
        perror("kill");
        return -1;
    }
    if (sig == SIGTERM || sig == SIGHUP || sig == SIGINT) {
        (void)kill((pid_t)pid, SIGCONT);
    }
    return 0;
}

void jobs_shutdown(void) {
    for (int i = 0; i < HAVEN_MAX_SHELL_JOBS; i++) {
        shell_job_t *j = &g_jobs.slots[i];
        if (j->state == JOB_RUNNING || j->state == JOB_STOPPED) {
            (void)kill(-j->pgid, SIGCONT);
            (void)kill(-j->pgid, SIGHUP);
        }
    }
    for (int i = 0; i < HAVEN_MAX_SHELL_JOBS; i++) {
        shell_job_t *j = &g_jobs.slots[i];
        if (j->state == JOB_RUNNING || j->state == JOB_STOPPED) {
            for (int p = 0; p < j->proc_count; p++) {
                if (!j->proc_done[p]) {
                    (void)waitpid(j->pids[p], NULL, WNOHANG);
                }
            }
            free_job_slot(j);
        }
    }
}

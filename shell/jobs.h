#ifndef HAVEN_SHELL_JOBS_H
#define HAVEN_SHELL_JOBS_H

#include <stdbool.h>
#include <sys/types.h>
#include <termios.h>

/*
 * shell/jobs.h — Shell Job Table, Process Groups & Terminal Control
 *
 * Responsibility:
 *   Tracks jobs launched directly by the shell (pipelines, foreground commands,
 *   and '&' background jobs), manages foreground terminal ownership via
 *   `tcsetpgrp()`, and routes SIGCHLD state changes between the shell job
 *   table and Developer B's CPU scheduler (`sched_on_proc_state_change()`).
 */

#define HAVEN_MAX_SHELL_JOBS 64
#define HAVEN_MAX_JOB_PROCS 32

typedef enum { JOB_FREE = 0, JOB_RUNNING = 1, JOB_STOPPED = 2, JOB_DONE = 3 } shell_job_state_t;

typedef struct {
    int id; /* 1-based user-facing job ID ([1], [2], ...) */
    pid_t pgid;
    pid_t pids[HAVEN_MAX_JOB_PROCS];
    bool proc_done[HAVEN_MAX_JOB_PROCS];
    bool proc_stopped[HAVEN_MAX_JOB_PROCS];
    int proc_count;
    int remaining;   /* Number of processes in the pipeline that have not exited */
    int last_status; /* waitpid status of the final pipeline stage */
    bool foreground;
    bool notified;
    bool has_tmodes;
    struct termios tmodes;
    shell_job_state_t state;
    char cmdline[256];
} shell_job_t;

/* Initializes the job subsystem with the shell's pipe, timer, and TTY handles. */
void jobs_init(int sigchld_read_fd, int sched_timer_fd, int tty_fd, pid_t shell_pgid,
               bool interactive);

/* Saves/restores the shell's canonical terminal attributes around child/smartclean runs. */
void jobs_restore_shell_tty(void);

/* Registers a newly forked pipeline/command in the job table. Returns job ID (>=1) or -1. */
int jobs_add(pid_t pgid, const pid_t *pids, int proc_count, const char *cmdline, bool foreground);

/*
 * Drains the SIGCHLD self-pipe and reaps all pending child status changes with
 * waitpid(-1, ..., WNOHANG | WUNTRACED | WCONTINUED), forwarding PIDs not in
 * the shell job table to `sched_on_proc_state_change()`.
 */
void jobs_drain_sigchld(void);

/*
 * Transfers terminal foreground control to `job_id` (if interactive), pumps the
 * poll() loop (keeping scheduler timer ticks and event_bus alive), and reclaims
 * terminal control once the job finishes or stops. Returns exit code (0..255).
 */
int jobs_wait_foreground(int job_id);

/* Prints completion/stop notices for background jobs and frees completed slots.
 * Returns true if any notice was printed. */
bool jobs_notify_and_reap(void);

/* Prints the current job table for the `jobs` builtin. */
void jobs_print_all(void);

/* Implements `fg` and `bg` builtins. `spec` may be NULL (most recent job), "1", or "%1". */
int jobs_bring_foreground(const char *spec);
int jobs_continue_background(const char *spec);

/* Sends `sig` to a PID or %jobspec (used by `kill` builtin). */
int jobs_send_signal(const char *target, int sig);

/* Terminates/cleans remaining shell-owned jobs on shell exit. */
void jobs_shutdown(void);

#endif /* HAVEN_SHELL_JOBS_H */

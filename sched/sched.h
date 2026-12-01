#ifndef HAVEN_SCHED_H
#define HAVEN_SCHED_H

#include <sys/types.h>
#include "haven_types.h"

/*
 * Scheduler module public interface (Owned by Developer B).
 * Hooked into Developer A's single-threaded poll() loop.
 */

/* Called once at shell startup; returns the timerfd to register in poll(), or -1 on error. */
int sched_init(void);

/* Called by poll() loop whenever the scheduler's timerfd becomes readable. */
void sched_on_timer_tick(void);

/* Called by poll() loop when SIGCHLD self-pipe reports a managed PID changed state. */
void sched_on_proc_state_change(pid_t pid, int wait_status);

/* Called when user runs `run [-p <prio>] <cmd...>` */
int sched_cmd_run(int argc, char **argv);

/* Called when user runs `sched <subcmd> ...` */
int sched_cmd_control(int argc, char **argv);

/* Cleanup on shell exit (stops/cleans remaining jobs, closes timerfd). */
void sched_shutdown(void);

/* Read-only helper to inspect job table count/entries (e.g., for snapshots). */
size_t sched_get_jobs(haven_job_info_t *out, size_t max_out);

#endif /* HAVEN_SCHED_H */

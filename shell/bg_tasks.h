#ifndef HAVEN_SHELL_BG_TASKS_H
#define HAVEN_SHELL_BG_TASKS_H

#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define HAVEN_BG_TASKS_MAX 8

/* Launches `smartclean_cmd_main(argc, argv)` asynchronously in a worker child process. */
int bg_tasks_start_smartclean(const char *label, int argc, char **argv);

/* Launches a self-contained SmartClean + Quarantine demo in a background worker. */
int bg_tasks_start_clean_demo(void);

/* Returns true if any background task or pipe is still active. */
bool bg_tasks_has_active(void);

/* Appends active background task pipe fds to `pfds`. Returns number of fds added. */
size_t bg_tasks_fill_pollfds(struct pollfd *pfds, size_t max_pfds, int *slot_map, bool *is_evt_map);

/* Drains readable output/event pipes and finalizes completed background tasks. */
void bg_tasks_handle_poll_events(const struct pollfd *pfds, size_t count, const int *slot_map,
                                 const bool *is_evt_map);

/* Reaps/records exit of a background worker PID (called from jobs_drain_sigchld). */
bool bg_tasks_on_pid_exit(pid_t pid, int wait_status);

/* Terminates and reaps any still-running background tasks on shell shutdown. */
void bg_tasks_shutdown(void);

#endif /* HAVEN_SHELL_BG_TASKS_H */

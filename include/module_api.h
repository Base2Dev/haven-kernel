#ifndef HAVEN_MODULE_API_H
#define HAVEN_MODULE_API_H

#include <sys/types.h>
#include "haven_types.h"
#include "events.h"

/*
 * Frozen inter-module contracts for Haven Kernel.
 * Modules interact exclusively through these entry points.
 */

/* --- Shell <-> Scheduler (owned by Dev B in sched/) --- */
int sched_init(void);
void sched_on_timer_tick(void);
void sched_on_proc_state_change(pid_t pid, int wait_status);
int sched_cmd_run(int argc, char **argv);
int sched_cmd_control(int argc, char **argv);
void sched_shutdown(void);

/* --- Shell <-> SmartClean (owned by Dev B in clean/) --- */
int smartclean_cmd_main(int argc, char **argv);

/* --- SmartClean <-> Quarantine/Undo (owned by Dev A in undo/) --- */
int haven_quarantine_path(const char *target_path, const char *command_context,
                          const char *batch_id);

#endif /* HAVEN_MODULE_API_H */

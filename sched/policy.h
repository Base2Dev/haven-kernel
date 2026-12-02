#ifndef HAVEN_SCHED_POLICY_H
#define HAVEN_SCHED_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "haven_types.h"

#define HAVEN_DEFAULT_QUANTUM_MS 100U
#define HAVEN_MIN_QUANTUM_MS 10U
#define HAVEN_MAX_QUANTUM_MS 5000U
#define HAVEN_DEFAULT_PRIO 5
#define HAVEN_AGING_INTERVAL_MS 500ULL
#define HAVEN_MLFQ_LEVELS 3
#define HAVEN_MLFQ_BOOST_MS 2000ULL

typedef struct {
    haven_job_info_t info;
    bool active;                  /* Slot occupied */
    bool initial_stop_pending;    /* Child raised SIGSTOP before execvp; waiting stop ack */
    uint32_t pending_sched_stops; /* Pending SIGSTOPs sent by scheduler awaiting waitpid */
    uint64_t ready_since_ms;      /* Timestamp when job entered READY queue */
    uint64_t last_dispatch_ms;    /* Timestamp when job last received SIGCONT */
    int effective_prio;           /* Priority after aging (lower = higher priority) */
    uint32_t slice_ticks;         /* Base ticks used in current MLFQ time slice */
} sched_job_t;

typedef struct {
    haven_sched_algo_t algo;
    uint32_t quantum_ms;
    bool aging_enabled;
    uint64_t last_boost_ms;

    /* Circular/ordered array of indices into sched_job_t jobs[HAVEN_MAX_JOBS] */
    int queue[HAVEN_MAX_JOBS];
    size_t count;
} sched_policy_state_t;

void policy_init(sched_policy_state_t *ps);
const char *policy_algo_name(haven_sched_algo_t algo);

/* Enqueue a READY job index according to the active policy. */
void policy_enqueue(sched_policy_state_t *ps, sched_job_t *jobs, int job_idx);

/* Remove a specific job index from the ready queue if present. */
void policy_remove(sched_policy_state_t *ps, int job_idx);

/* Pop the next best job index to run, or -1 if none ready (skips initial_stop_pending). */
int policy_pop_next(sched_policy_state_t *ps, const sched_job_t *jobs);

/* Rebuild queue order from scratch after a live policy switch. */
void policy_rebuild(sched_policy_state_t *ps, sched_job_t *jobs);

/* Apply aging (Priority) or periodic boost (MLFQ) at timer tick. Returns true if boosted. */
bool policy_on_tick(sched_policy_state_t *ps, sched_job_t *jobs, uint64_t now_ms);

/* Decide whether the currently running job should be preempted on this tick. */
bool policy_should_preempt(const sched_policy_state_t *ps, const sched_job_t *jobs,
                           int running_idx);

/* Format ready-queue PIDs as JSON array string (e.g. "[4122,4125]"). */
void policy_format_queue_json(const sched_policy_state_t *ps, const sched_job_t *jobs, char *buf,
                              size_t buf_sz);

#endif /* HAVEN_SCHED_POLICY_H */

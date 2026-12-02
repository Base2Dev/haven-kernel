#include "sched/policy.h"

#include <stdio.h>
#include <string.h>

void policy_init(sched_policy_state_t *ps) {
    memset(ps, 0, sizeof(*ps));
    ps->algo = HAVEN_ALGO_RR;
    ps->quantum_ms = HAVEN_DEFAULT_QUANTUM_MS;
    ps->aging_enabled = true;
    ps->last_boost_ms = 0;
    ps->count = 0;
}

const char *policy_algo_name(haven_sched_algo_t algo) {
    switch (algo) {
    case HAVEN_ALGO_RR:
        return "rr";
    case HAVEN_ALGO_PRIORITY_PREEMPT:
        return "priority";
    case HAVEN_ALGO_PRIORITY_NONPREEMPT:
        return "priority_np";
    case HAVEN_ALGO_MLFQ:
        return "mlfq";
    default:
        return "unknown";
    }
}

static bool queue_contains(const sched_policy_state_t *ps, int job_idx) {
    for (size_t i = 0; i < ps->count; i++) {
        if (ps->queue[i] == job_idx) {
            return true;
        }
    }
    return false;
}

static int job_rank(const sched_policy_state_t *ps, const sched_job_t *job) {
    if (ps->algo == HAVEN_ALGO_PRIORITY_PREEMPT || ps->algo == HAVEN_ALGO_PRIORITY_NONPREEMPT) {
        return job->effective_prio;
    }
    if (ps->algo == HAVEN_ALGO_MLFQ) {
        return job->info.mlfq_level;
    }
    return 0;
}

void policy_enqueue(sched_policy_state_t *ps, sched_job_t *jobs, int job_idx) {
    if (job_idx < 0 || job_idx >= HAVEN_MAX_JOBS || ps->count >= HAVEN_MAX_JOBS) {
        return;
    }
    if (queue_contains(ps, job_idx)) {
        return;
    }

    if (ps->algo == HAVEN_ALGO_RR) {
        ps->queue[ps->count++] = job_idx;
        return;
    }

    /* Priority & MLFQ: insert maintaining ascending rank, FIFO (ready_since_ms) on ties. */
    int rank = job_rank(ps, &jobs[job_idx]);
    uint64_t ready_ts = jobs[job_idx].ready_since_ms;
    size_t pos = ps->count;
    for (size_t i = 0; i < ps->count; i++) {
        const sched_job_t *existing = &jobs[ps->queue[i]];
        int existing_rank = job_rank(ps, existing);
        if (rank < existing_rank ||
            (rank == existing_rank && ready_ts < existing->ready_since_ms)) {
            pos = i;
            break;
        }
    }
    for (size_t i = ps->count; i > pos; i--) {
        ps->queue[i] = ps->queue[i - 1];
    }
    ps->queue[pos] = job_idx;
    ps->count++;
}

void policy_remove(sched_policy_state_t *ps, int job_idx) {
    for (size_t i = 0; i < ps->count; i++) {
        if (ps->queue[i] == job_idx) {
            for (size_t j = i; j + 1 < ps->count; j++) {
                ps->queue[j] = ps->queue[j + 1];
            }
            ps->count--;
            return;
        }
    }
}

int policy_pop_next(sched_policy_state_t *ps, const sched_job_t *jobs) {
    for (size_t i = 0; i < ps->count; i++) {
        int idx = ps->queue[i];
        if (!jobs[idx].active || jobs[idx].info.state != HAVEN_PROC_READY) {
            continue;
        }
        /* Wait until child hits its initial SIGSTOP before sending SIGCONT */
        if (jobs[idx].initial_stop_pending) {
            continue;
        }
        for (size_t j = i; j + 1 < ps->count; j++) {
            ps->queue[j] = ps->queue[j + 1];
        }
        ps->count--;
        return idx;
    }
    return -1;
}

void policy_rebuild(sched_policy_state_t *ps, sched_job_t *jobs) {
    ps->count = 0;
    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        if (jobs[i].active && jobs[i].info.state == HAVEN_PROC_READY) {
            policy_enqueue(ps, jobs, i);
        }
    }
}

bool policy_on_tick(sched_policy_state_t *ps, sched_job_t *jobs, uint64_t now_ms) {
    if (ps->algo == HAVEN_ALGO_PRIORITY_PREEMPT || ps->algo == HAVEN_ALGO_PRIORITY_NONPREEMPT) {
        if (!ps->aging_enabled) {
            return false;
        }
        bool changed = false;
        for (size_t i = 0; i < ps->count; i++) {
            int idx = ps->queue[i];
            sched_job_t *j = &jobs[idx];
            if (!j->active || j->info.state != HAVEN_PROC_READY) {
                continue;
            }
            if (now_ms > j->ready_since_ms) {
                uint64_t waited = now_ms - j->ready_since_ms;
                uint64_t boost = waited / HAVEN_AGING_INTERVAL_MS;
                int target_prio =
                    (boost >= (uint64_t)j->info.priority) ? 0 : (j->info.priority - (int)boost);
                if (target_prio != j->effective_prio) {
                    j->effective_prio = target_prio;
                    changed = true;
                }
            }
        }
        if (changed) {
            policy_rebuild(ps, jobs);
        }
        return false;
    }

    if (ps->algo == HAVEN_ALGO_MLFQ) {
        if (ps->last_boost_ms == 0) {
            ps->last_boost_ms = now_ms;
            return false;
        }
        if (now_ms - ps->last_boost_ms >= HAVEN_MLFQ_BOOST_MS) {
            ps->last_boost_ms = now_ms;
            bool boosted = false;
            for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
                if (jobs[i].active && jobs[i].info.state != HAVEN_PROC_DONE) {
                    if (jobs[i].info.mlfq_level != 0) {
                        jobs[i].info.mlfq_level = 0;
                        jobs[i].slice_ticks = 0;
                        boosted = true;
                    }
                }
            }
            if (boosted) {
                policy_rebuild(ps, jobs);
            }
            return boosted;
        }
    }
    return false;
}

bool policy_should_preempt(const sched_policy_state_t *ps, const sched_job_t *jobs,
                           int running_idx) {
    if (running_idx < 0 || running_idx >= HAVEN_MAX_JOBS) {
        return false;
    }
    const sched_job_t *running = &jobs[running_idx];

    switch (ps->algo) {
    case HAVEN_ALGO_RR:
        return ps->count > 0;

    case HAVEN_ALGO_PRIORITY_NONPREEMPT:
        return false;

    case HAVEN_ALGO_PRIORITY_PREEMPT:
        if (ps->count == 0) {
            return false;
        }
        /* Preempt if a ready job has strictly higher priority or equal priority (RR fairness) */
        return jobs[ps->queue[0]].effective_prio <= running->effective_prio;

    case HAVEN_ALGO_MLFQ: {
        if (ps->count == 0) {
            return false;
        }
        uint32_t allowed_ticks = 1U << (unsigned)running->info.mlfq_level;
        if (running->slice_ticks >= allowed_ticks) {
            return true;
        }
        /* Also preempt if a higher-priority MLFQ queue has a ready job */
        if (jobs[ps->queue[0]].info.mlfq_level < running->info.mlfq_level) {
            return true;
        }
        return false;
    }
    default:
        return false;
    }
}

void policy_format_queue_json(const sched_policy_state_t *ps, const sched_job_t *jobs, char *buf,
                              size_t buf_sz) {
    if (buf_sz < 3) {
        if (buf_sz > 0) {
            buf[0] = '\0';
        }
        return;
    }
    size_t pos = 0;
    buf[pos++] = '[';
    for (size_t i = 0; i < ps->count; i++) {
        int idx = ps->queue[i];
        int n =
            snprintf(buf + pos, buf_sz - pos, "%s%d", (i == 0) ? "" : ",", (int)jobs[idx].info.pid);
        if (n < 0 || (size_t)n >= buf_sz - pos - 1) {
            break;
        }
        pos += (size_t)n;
    }
    buf[pos++] = ']';
    buf[pos] = '\0';
}

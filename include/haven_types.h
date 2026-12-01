#ifndef HAVEN_TYPES_H
#define HAVEN_TYPES_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define HAVEN_MAX_JOBS 64
#define HAVEN_MAX_PATH 4096
#define HAVEN_SOCK_PATH "/tmp/haven.sock"

typedef enum {
    HAVEN_PROC_READY = 0,
    HAVEN_PROC_RUNNING = 1,
    HAVEN_PROC_STOPPED = 2,
    HAVEN_PROC_DONE = 3
} haven_proc_state_t;

typedef enum {
    HAVEN_ALGO_RR = 0,
    HAVEN_ALGO_PRIORITY_PREEMPT = 1,
    HAVEN_ALGO_PRIORITY_NONPREEMPT = 2,
    HAVEN_ALGO_MLFQ = 3
} haven_sched_algo_t;

typedef struct {
    pid_t pid;
    pid_t pgid;
    char name[64];
    int priority;
    int mlfq_level;
    haven_proc_state_t state;
    uint64_t arrival_ms;
    uint64_t first_response_ms;
    uint64_t finish_ms;
    uint64_t cpu_ms;
    uint64_t waiting_ms;
    uint64_t turnaround_ms;
    uint64_t context_switches;
} haven_job_info_t;

#endif /* HAVEN_TYPES_H */

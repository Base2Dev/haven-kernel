#include "sched/sched.h"
#include "sched/policy.h"
#include "events.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int timer_fd;
    int running_idx;
    sched_policy_state_t policy;
    sched_job_t jobs[HAVEN_MAX_JOBS];
    uint64_t total_context_switches;
    long clk_tck;
    bool initialized;
} sched_ctx_t;

static sched_ctx_t g_sched = {
    .timer_fd = -1,
    .running_idx = -1,
    .total_context_switches = 0,
    .clk_tck = 100,
    .initialized = false,
};

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void timer_arm(uint32_t quantum_ms) {
    if (g_sched.timer_fd < 0) {
        return;
    }
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    if (quantum_ms > 0) {
        its.it_interval.tv_sec = (time_t)(quantum_ms / 1000U);
        its.it_interval.tv_nsec = (long)((quantum_ms % 1000U) * 1000000UL);
        its.it_value = its.it_interval;
    }
    (void)timerfd_settime(g_sched.timer_fd, 0, &its, NULL);
}

static bool any_active_jobs(void) {
    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        if (g_sched.jobs[i].active && g_sched.jobs[i].info.state != HAVEN_PROC_DONE) {
            return true;
        }
    }
    return false;
}

static void sync_timer_arming(void) {
    if (any_active_jobs()) {
        timer_arm(g_sched.policy.quantum_ms);
    } else {
        timer_arm(0);
    }
}

/*
 * Reads /proc/<pid>/stat to obtain total CPU time (utime + stime) in ms
 * and optionally the single-character process state ('R', 'S', 'T', 'Z', ...).
 */
static bool read_proc_stat(pid_t pid, uint64_t *cpu_ms_out, char *state_out) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return false;
    }
    buf[n] = '\0';

    /* comm field (2) is wrapped in parentheses and may itself contain spaces/parens */
    const char *rparen = strrchr(buf, ')');
    if (rparen == NULL || rparen[1] != ' ') {
        return false;
    }

    char st = '?';
    unsigned long long utime = 0;
    unsigned long long stime = 0;
    int parsed = sscanf(rparen + 2, "%c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &st,
                        &utime, &stime);
    if (parsed < 1) {
        return false;
    }
    if (state_out != NULL) {
        *state_out = st;
    }
    if (parsed == 3 && cpu_ms_out != NULL && g_sched.clk_tck > 0) {
        *cpu_ms_out = ((uint64_t)(utime + stime) * 1000ULL) / (uint64_t)g_sched.clk_tck;
    }
    return true;
}

static void refresh_job_cpu(sched_job_t *job) {
    if (job == NULL || !job->active || job->info.state == HAVEN_PROC_DONE) {
        return;
    }
    uint64_t cpu = 0;
    if (read_proc_stat(job->info.pid, &cpu, NULL)) {
        if (cpu >= job->info.cpu_ms) {
            job->info.cpu_ms = cpu;
        }
    }
}

static int send_group_signal(const sched_job_t *job, int sig) {
    if (job->info.pgid > 0 && kill(-job->info.pgid, sig) == 0) {
        return 0;
    }
    return kill(job->info.pid, sig);
}

static void emit_sched_event(const char *action, const sched_job_t *job) {
    char qbuf[512];
    char payload[768];
    policy_format_queue_json(&g_sched.policy, g_sched.jobs, qbuf, sizeof(qbuf));

    int pid_val = (job != NULL) ? (int)job->info.pid : 0;
    uint64_t cpu_val = (job != NULL) ? job->info.cpu_ms : 0;
    uint64_t wait_val = (job != NULL) ? job->info.waiting_ms : 0;
    uint64_t sw_val = (job != NULL) ? job->info.context_switches : g_sched.total_context_switches;

    snprintf(payload, sizeof(payload),
             "\"pid\":%d,\"algo\":\"%s\",\"queue\":%s,\"quantum_ms\":%u,"
             "\"cpu_ms\":%" PRIu64 ",\"wait_ms\":%" PRIu64 ",\"switches\":%" PRIu64,
             pid_val, policy_algo_name(g_sched.policy.algo), qbuf, g_sched.policy.quantum_ms,
             cpu_val, wait_val, sw_val);
    haven_emit_event(HAVEN_EVT_SCHED, action, payload);
}

static void emit_proc_event(const char *action, const sched_job_t *job) {
    char esc_name[192];
    char payload[384];
    haven_json_escape(esc_name, sizeof(esc_name), job->info.name);
    const char *state_str = "done";
    if (job->info.state == HAVEN_PROC_READY) {
        state_str = "ready";
    } else if (job->info.state == HAVEN_PROC_RUNNING) {
        state_str = "running";
    } else if (job->info.state == HAVEN_PROC_STOPPED) {
        state_str = "stopped";
    }
    snprintf(payload, sizeof(payload),
             "\"pid\":%d,\"name\":\"%s\",\"prio\":%d,\"state\":\"%s\","
             "\"cpu_ms\":%" PRIu64 ",\"waiting_ms\":%" PRIu64 ",\"turnaround_ms\":%" PRIu64,
             (int)job->info.pid, esc_name, job->info.priority, state_str, job->info.cpu_ms,
             job->info.waiting_ms, job->info.turnaround_ms);
    haven_emit_event(HAVEN_EVT_PROC, action, payload);
}

static void dispatch_next(uint64_t t_ms) {
    if (g_sched.running_idx != -1) {
        return;
    }

    int next_idx = policy_pop_next(&g_sched.policy, g_sched.jobs);
    if (next_idx < 0) {
        return;
    }

    sched_job_t *job = &g_sched.jobs[next_idx];
    if (job->info.first_response_ms == 0 && job->info.context_switches == 0) {
        job->info.first_response_ms =
            (t_ms >= job->info.arrival_ms) ? (t_ms - job->info.arrival_ms) : 0;
    }
    if (t_ms > job->ready_since_ms) {
        job->info.waiting_ms += (t_ms - job->ready_since_ms);
    }

    job->info.state = HAVEN_PROC_RUNNING;
    job->effective_prio = job->info.priority;
    job->last_dispatch_ms = t_ms;
    job->slice_ticks = 0;
    job->info.context_switches++;
    g_sched.total_context_switches++;
    g_sched.running_idx = next_idx;

    if (send_group_signal(job, SIGCONT) != 0 && errno == ESRCH) {
        /* Process disappeared before dispatch */
        job->info.state = HAVEN_PROC_DONE;
        job->info.finish_ms = t_ms;
        job->info.turnaround_ms =
            (t_ms >= job->info.arrival_ms) ? (t_ms - job->info.arrival_ms) : 0;
        g_sched.running_idx = -1;
        emit_proc_event("exit", job);
        emit_sched_event("complete", job);
        dispatch_next(t_ms);
        return;
    }

    emit_sched_event("dispatch", job);
}

static void preempt_running(uint64_t t_ms) {
    if (g_sched.running_idx < 0) {
        return;
    }
    sched_job_t *job = &g_sched.jobs[g_sched.running_idx];
    refresh_job_cpu(job);

    if (send_group_signal(job, SIGSTOP) == 0) {
        job->pending_sched_stops++;
    }

    if (g_sched.policy.algo == HAVEN_ALGO_MLFQ) {
        uint32_t allowed = 1U << (unsigned)job->info.mlfq_level;
        if (job->slice_ticks >= allowed && job->info.mlfq_level + 1 < HAVEN_MLFQ_LEVELS) {
            job->info.mlfq_level++;
        }
    }

    job->info.state = HAVEN_PROC_READY;
    job->ready_since_ms = t_ms;
    job->effective_prio = job->info.priority;
    job->slice_ticks = 0;

    int prev_idx = g_sched.running_idx;
    g_sched.running_idx = -1;
    policy_enqueue(&g_sched.policy, g_sched.jobs, prev_idx);

    emit_sched_event("preempt", job);
}

static int find_job_by_pid(pid_t pid) {
    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        if (g_sched.jobs[i].active && g_sched.jobs[i].info.pid == pid) {
            return i;
        }
    }
    return -1;
}

static int alloc_job_slot(void) {
    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        if (!g_sched.jobs[i].active) {
            return i;
        }
    }
    /* Reuse oldest completed job slot if table is full */
    int oldest_done = -1;
    uint64_t oldest_finish = UINT64_MAX;
    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        if (g_sched.jobs[i].info.state == HAVEN_PROC_DONE &&
            g_sched.jobs[i].info.finish_ms < oldest_finish) {
            oldest_finish = g_sched.jobs[i].info.finish_ms;
            oldest_done = i;
        }
    }
    return oldest_done;
}

int sched_init(void) {
    if (g_sched.initialized && g_sched.timer_fd >= 0) {
        return g_sched.timer_fd;
    }

    memset(&g_sched, 0, sizeof(g_sched));
    g_sched.running_idx = -1;
    long tck = sysconf(_SC_CLK_TCK);
    g_sched.clk_tck = (tck > 0) ? tck : 100;
    policy_init(&g_sched.policy);

    g_sched.timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (g_sched.timer_fd < 0) {
        return -1;
    }

    g_sched.initialized = true;
    return g_sched.timer_fd;
}

void sched_on_timer_tick(void) {
    if (!g_sched.initialized || g_sched.timer_fd < 0) {
        return;
    }

    uint64_t expirations = 0;
    while (read(g_sched.timer_fd, &expirations, sizeof(expirations)) > 0) {
        /* Drain pending timer expirations */
    }

    uint64_t t_ms = now_ms();

    if (g_sched.running_idx >= 0) {
        sched_job_t *running = &g_sched.jobs[g_sched.running_idx];
        refresh_job_cpu(running);
        running->slice_ticks++;
    }

    if (policy_on_tick(&g_sched.policy, g_sched.jobs, t_ms)) {
        emit_sched_event("boost",
                         (g_sched.running_idx >= 0) ? &g_sched.jobs[g_sched.running_idx] : NULL);
    }

    if (g_sched.running_idx >= 0) {
        if (policy_should_preempt(&g_sched.policy, g_sched.jobs, g_sched.running_idx)) {
            preempt_running(t_ms);
        } else if (g_sched.policy.algo == HAVEN_ALGO_MLFQ) {
            sched_job_t *running = &g_sched.jobs[g_sched.running_idx];
            uint32_t allowed = 1U << (unsigned)running->info.mlfq_level;
            if (running->slice_ticks >= allowed) {
                if (running->info.mlfq_level + 1 < HAVEN_MLFQ_LEVELS) {
                    running->info.mlfq_level++;
                }
                running->slice_ticks = 0;
            }
        }
    }

    if (g_sched.running_idx < 0) {
        dispatch_next(t_ms);
    }
}

void sched_on_proc_state_change(pid_t pid, int wait_status) {
    if (!g_sched.initialized) {
        return;
    }

    int idx = find_job_by_pid(pid);
    if (idx < 0) {
        return;
    }

    sched_job_t *job = &g_sched.jobs[idx];
    uint64_t t_ms = now_ms();

    if (WIFEXITED(wait_status) || WIFSIGNALED(wait_status)) {
        refresh_job_cpu(job);
        job->info.finish_ms = t_ms;
        job->info.turnaround_ms =
            (t_ms >= job->info.arrival_ms) ? (t_ms - job->info.arrival_ms) : 0;
        if (job->info.state == HAVEN_PROC_READY && t_ms > job->ready_since_ms) {
            job->info.waiting_ms += (t_ms - job->ready_since_ms);
        }
        job->info.state = HAVEN_PROC_DONE;
        job->initial_stop_pending = false;

        if (g_sched.running_idx == idx) {
            g_sched.running_idx = -1;
        } else {
            policy_remove(&g_sched.policy, idx);
        }

        emit_proc_event("exit", job);
        emit_sched_event("complete", job);

        dispatch_next(t_ms);
        sync_timer_arming();
        return;
    }

    if (WIFSTOPPED(wait_status)) {
        if (job->initial_stop_pending) {
            job->initial_stop_pending = false;
            if (g_sched.running_idx < 0) {
                dispatch_next(t_ms);
            }
            return;
        }
        if (job->pending_sched_stops > 0) {
            job->pending_sched_stops--;
            return;
        }
        /* External SIGSTOP/SIGTSTP */
        if (g_sched.running_idx == idx) {
            g_sched.running_idx = -1;
        } else {
            policy_remove(&g_sched.policy, idx);
        }
        job->info.state = HAVEN_PROC_STOPPED;
        emit_proc_event("stop", job);
        dispatch_next(t_ms);
        sync_timer_arming();
        return;
    }

    if (WIFCONTINUED(wait_status)) {
        if (job->info.state == HAVEN_PROC_STOPPED) {
            if (g_sched.running_idx >= 0 && send_group_signal(job, SIGSTOP) == 0) {
                job->pending_sched_stops++;
            }
            job->info.state = HAVEN_PROC_READY;
            job->ready_since_ms = t_ms;
            policy_enqueue(&g_sched.policy, g_sched.jobs, idx);
            if (g_sched.running_idx < 0) {
                dispatch_next(t_ms);
            }
            sync_timer_arming();
        }
    }
}

int sched_cmd_run(int argc, char **argv) {
    if (!g_sched.initialized) {
        fprintf(stderr, "sched: scheduler not initialized\n");
        return -1;
    }

    int prio = HAVEN_DEFAULT_PRIO;
    int arg_i = 1;

    while (arg_i < argc && argv[arg_i][0] == '-') {
        if (strcmp(argv[arg_i], "-p") == 0) {
            if (arg_i + 1 >= argc) {
                fprintf(stderr, "Usage: run [-p <priority>] <command> [args...]\n");
                return -1;
            }
            char *endp = NULL;
            long val = strtol(argv[arg_i + 1], &endp, 10);
            if (argv[arg_i + 1][0] == '\0' || *endp != '\0' || val < 0 || val > 99) {
                fprintf(stderr, "run: invalid priority '%s' (must be 0..99)\n", argv[arg_i + 1]);
                return -1;
            }
            prio = (int)val;
            arg_i += 2;
        } else if (strcmp(argv[arg_i], "--") == 0) {
            arg_i++;
            break;
        } else {
            fprintf(stderr, "run: unknown option '%s'\n", argv[arg_i]);
            return -1;
        }
    }

    if (arg_i >= argc) {
        fprintf(stderr, "Usage: run [-p <priority>] <command> [args...]\n");
        return -1;
    }

    int slot = alloc_job_slot();
    if (slot < 0) {
        fprintf(stderr, "sched: job table full (max %d active jobs)\n", HAVEN_MAX_JOBS);
        return -1;
    }

    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);

        /* Start stopped so the user-level scheduler controls initial dispatch */
        raise(SIGSTOP);
        execvp(argv[arg_i], &argv[arg_i]);
        perror("execvp");
        _exit(127);
    }

    (void)setpgid(pid, pid);

    uint64_t t_ms = now_ms();
    sched_job_t *job = &g_sched.jobs[slot];
    memset(job, 0, sizeof(*job));
    job->active = true;
    job->initial_stop_pending = true;
    job->info.pid = pid;
    job->info.pgid = pid;
    job->info.priority = prio;
    job->effective_prio = prio;
    job->info.mlfq_level = 0;
    job->info.state = HAVEN_PROC_READY;
    job->info.arrival_ms = t_ms;
    job->ready_since_ms = t_ms;

    const char *base = strrchr(argv[arg_i], '/');
    const char *name = (base != NULL) ? base + 1 : argv[arg_i];
    snprintf(job->info.name, sizeof(job->info.name), "%.*s", (int)(sizeof(job->info.name) - 1),
             name);

    policy_enqueue(&g_sched.policy, g_sched.jobs, slot);
    emit_proc_event("spawn", job);
    sync_timer_arming();

    /* If child has already stopped, dispatch immediately when CPU is idle */
    if (g_sched.running_idx < 0) {
        dispatch_next(t_ms);
    }

    printf("[sched] queued pid %d (%s, prio=%d)\n", (int)pid, job->info.name, prio);
    return 0;
}

static void print_sched_show(void) {
    printf("Algorithm : %s (quantum=%u ms, aging=%s)\n", policy_algo_name(g_sched.policy.algo),
           g_sched.policy.quantum_ms, g_sched.policy.aging_enabled ? "on" : "off");
    printf("Switches  : %" PRIu64 "\n", g_sched.total_context_switches);
    printf("%-7s %-16s %-5s %-5s %-8s %-9s %-9s %-8s\n", "PID", "NAME", "PRIO", "MLFQ", "STATE",
           "CPU(ms)", "WAIT(ms)", "SW");

    uint64_t t_ms = now_ms();
    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        sched_job_t *j = &g_sched.jobs[i];
        if (!j->active) {
            continue;
        }
        refresh_job_cpu(j);
        const char *st = "DONE";
        uint64_t wait_ms = j->info.waiting_ms;
        if (j->info.state == HAVEN_PROC_RUNNING) {
            st = "RUN";
        } else if (j->info.state == HAVEN_PROC_READY) {
            st = "READY";
            if (t_ms > j->ready_since_ms) {
                wait_ms += (t_ms - j->ready_since_ms);
            }
        } else if (j->info.state == HAVEN_PROC_STOPPED) {
            st = "STOP";
        }
        printf("%-7d %-16s %-5d Q%-4d %-8s %-9" PRIu64 " %-9" PRIu64 " %-8" PRIu64 "\n",
               (int)j->info.pid, j->info.name, j->info.priority, j->info.mlfq_level, st,
               j->info.cpu_ms, wait_ms, j->info.context_switches);
    }
}

static void print_sched_stats(void) {
    uint64_t sum_wait = 0;
    uint64_t sum_turn = 0;
    uint64_t sum_resp = 0;
    uint64_t sum_cpu = 0;
    size_t completed = 0;
    size_t active_or_done = 0;

    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        sched_job_t *j = &g_sched.jobs[i];
        if (!j->active) {
            continue;
        }
        active_or_done++;
        sum_cpu += j->info.cpu_ms;
        if (j->info.state == HAVEN_PROC_DONE) {
            completed++;
            sum_wait += j->info.waiting_ms;
            sum_turn += j->info.turnaround_ms;
            sum_resp += j->info.first_response_ms;
        }
    }

    printf("Scheduler Statistics (%s)\n", policy_algo_name(g_sched.policy.algo));
    printf("  Total jobs tracked : %zu (%zu completed)\n", active_or_done, completed);
    printf("  Context switches   : %" PRIu64 "\n", g_sched.total_context_switches);
    printf("  Total CPU time     : %" PRIu64 " ms\n", sum_cpu);
    if (completed > 0) {
        printf("  Avg waiting time   : %.2f ms\n", (double)sum_wait / (double)completed);
        printf("  Avg turnaround time: %.2f ms\n", (double)sum_turn / (double)completed);
        printf("  Avg response time  : %.2f ms\n", (double)sum_resp / (double)completed);
    } else {
        printf("  (No completed jobs yet for turnaround/waiting averages)\n");
    }
}

static bool parse_pid_arg(const char *s, pid_t *out) {
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    char *endp = NULL;
    long val = strtol(s, &endp, 10);
    if (*endp != '\0' || val <= 0) {
        return false;
    }
    *out = (pid_t)val;
    return true;
}

static int find_Running_or_ready_idx(bool prefer_latest) {
    if (!prefer_latest && g_sched.running_idx >= 0) {
        return g_sched.running_idx;
    }
    int best = -1;
    uint64_t best_arr = 0;
    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        const sched_job_t *j = &g_sched.jobs[i];
        if (!j->active) {
            continue;
        }
        if (j->info.state == HAVEN_PROC_RUNNING || j->info.state == HAVEN_PROC_READY) {
            if (!prefer_latest) {
                return i;
            }
            if (best < 0 || j->info.arrival_ms >= best_arr) {
                best = i;
                best_arr = j->info.arrival_ms;
            }
        }
    }
    return best;
}

static int sched_ctrl_pause(int argc, char **argv) {
    int idx = -1;
    if (argc < 3 || strcmp(argv[2], "running") == 0 || strcmp(argv[2], "active") == 0) {
        idx = find_Running_or_ready_idx(false);
        if (idx < 0) {
            printf("[sched] no running or ready job to pause (run 'demo sched' first)\n");
            return 0;
        }
    } else if (strcmp(argv[2], "latest") == 0) {
        idx = find_Running_or_ready_idx(true);
        if (idx < 0) {
            printf("[sched] no running or ready job to pause (run 'demo sched' first)\n");
            return 0;
        }
    } else {
        pid_t pid = 0;
        if (!parse_pid_arg(argv[2], &pid)) {
            fprintf(stderr, "Usage: sched pause [pid | running | latest]\n");
            return -1;
        }
        idx = find_job_by_pid(pid);
        if (idx < 0 || g_sched.jobs[idx].info.state == HAVEN_PROC_DONE) {
            fprintf(stderr, "sched: no active job with pid %d\n", (int)pid);
            return -1;
        }
    }

    sched_job_t *job = &g_sched.jobs[idx];
    pid_t pid = job->info.pid;
    if (job->info.state == HAVEN_PROC_STOPPED) {
        printf("[sched] pid %d (%s) is already paused\n", (int)pid, job->info.name);
        return 0;
    }

    uint64_t t_ms = now_ms();
    if (g_sched.running_idx == idx) {
        refresh_job_cpu(job);
        if (send_group_signal(job, SIGSTOP) == 0) {
            job->pending_sched_stops++;
        }
        g_sched.running_idx = -1;
    } else {
        if (t_ms > job->ready_since_ms) {
            job->info.waiting_ms += (t_ms - job->ready_since_ms);
        }
        policy_remove(&g_sched.policy, idx);
    }

    job->initial_stop_pending = false;
    job->info.state = HAVEN_PROC_STOPPED;
    emit_proc_event("stop", job);
    dispatch_next(t_ms);
    sync_timer_arming();
    printf("[sched] paused pid %d (%s)\n", (int)pid, job->info.name);
    return 0;
}

static void resume_single_idx(int idx, uint64_t t_ms) {
    sched_job_t *job = &g_sched.jobs[idx];
    job->initial_stop_pending = false;
    job->info.state = HAVEN_PROC_READY;
    job->ready_since_ms = t_ms;
    policy_enqueue(&g_sched.policy, g_sched.jobs, idx);
    emit_proc_event("resume", job);
    printf("[sched] resumed pid %d (%s)\n", (int)job->info.pid, job->info.name);
}

static int sched_ctrl_resume(int argc, char **argv) {
    uint64_t t_ms = now_ms();
    if (argc >= 3 && strcmp(argv[2], "all") == 0) {
        int resumed = 0;
        for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
            if (g_sched.jobs[i].active && g_sched.jobs[i].info.state == HAVEN_PROC_STOPPED) {
                resume_single_idx(i, t_ms);
                resumed++;
            }
        }
        if (resumed == 0) {
            printf("[sched] no paused jobs to resume\n");
            return 0;
        }
        if (g_sched.running_idx < 0) {
            dispatch_next(t_ms);
        }
        sync_timer_arming();
        return 0;
    }

    int idx = -1;
    if (argc < 3 || strcmp(argv[2], "latest") == 0) {
        uint64_t best_arr = 0;
        for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
            if (g_sched.jobs[i].active && g_sched.jobs[i].info.state == HAVEN_PROC_STOPPED) {
                if (idx < 0 || g_sched.jobs[i].info.arrival_ms >= best_arr) {
                    idx = i;
                    best_arr = g_sched.jobs[i].info.arrival_ms;
                }
            }
        }
        if (idx < 0) {
            printf("[sched] no paused job to resume\n");
            return 0;
        }
    } else {
        pid_t pid = 0;
        if (!parse_pid_arg(argv[2], &pid)) {
            fprintf(stderr, "Usage: sched resume [pid | all]\n");
            return -1;
        }
        idx = find_job_by_pid(pid);
        if (idx < 0 || g_sched.jobs[idx].info.state == HAVEN_PROC_DONE) {
            fprintf(stderr, "sched: no active job with pid %d\n", (int)pid);
            return -1;
        }
    }

    sched_job_t *job = &g_sched.jobs[idx];
    if (job->info.state != HAVEN_PROC_STOPPED) {
        printf("[sched] pid %d (%s) is already active\n", (int)job->info.pid, job->info.name);
        return 0;
    }

    resume_single_idx(idx, t_ms);
    if (g_sched.running_idx < 0) {
        dispatch_next(t_ms);
    }
    sync_timer_arming();
    return 0;
}

static int sched_ctrl_prio(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: sched prio <pid | lowest | running> <0-99>\n");
        return -1;
    }
    char *endp = NULL;
    long prio = strtol(argv[3], &endp, 10);
    if (argv[3][0] == '\0' || *endp != '\0' || prio < 0 || prio > 99) {
        fprintf(stderr, "sched: invalid priority '%s' (must be 0..99)\n", argv[3]);
        return -1;
    }

    int idx = -1;
    if (strcmp(argv[2], "lowest") == 0) {
        int worst_prio = -1;
        for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
            const sched_job_t *j = &g_sched.jobs[i];
            if (j->active && j->info.state != HAVEN_PROC_DONE && j->info.priority > worst_prio) {
                worst_prio = j->info.priority;
                idx = i;
            }
        }
        if (idx < 0) {
            printf("[sched] no active job to reprioritize (run 'demo sched' first)\n");
            return 0;
        }
    } else if (strcmp(argv[2], "running") == 0) {
        idx = find_Running_or_ready_idx(false);
        if (idx < 0) {
            printf("[sched] no active job to reprioritize (run 'demo sched' first)\n");
            return 0;
        }
    } else {
        pid_t pid = 0;
        if (!parse_pid_arg(argv[2], &pid)) {
            fprintf(stderr, "Usage: sched prio <pid | lowest | running> <0-99>\n");
            return -1;
        }
        idx = find_job_by_pid(pid);
        if (idx < 0 || g_sched.jobs[idx].info.state == HAVEN_PROC_DONE) {
            fprintf(stderr, "sched: no active job with pid %d\n", (int)pid);
            return -1;
        }
    }

    sched_job_t *job = &g_sched.jobs[idx];
    job->info.priority = (int)prio;
    job->effective_prio = (int)prio;
    policy_rebuild(&g_sched.policy, g_sched.jobs);
    emit_proc_event("prio", job);

    if (g_sched.running_idx >= 0 &&
        policy_should_preempt(&g_sched.policy, g_sched.jobs, g_sched.running_idx)) {
        uint64_t t_ms = now_ms();
        preempt_running(t_ms);
        dispatch_next(t_ms);
    }
    emit_sched_event("policy_change",
                     (g_sched.running_idx >= 0) ? &g_sched.jobs[g_sched.running_idx] : NULL);
    printf("[sched] pid %d (%s) priority -> %d\n", (int)job->info.pid, job->info.name, (int)prio);
    return 0;
}

static int sched_ctrl_kill(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[2], "all") == 0) {
        int killed = 0;
        for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
            sched_job_t *j = &g_sched.jobs[i];
            if (j->active && j->info.state != HAVEN_PROC_DONE) {
                (void)send_group_signal(j, SIGTERM);
                (void)send_group_signal(j, SIGCONT);
                killed++;
            }
        }
        if (killed == 0) {
            printf("[sched] no active jobs to terminate\n");
        } else {
            printf("[sched] sent SIGTERM to %d scheduled job(s)\n", killed);
        }
        return 0;
    }

    int idx = -1;
    if (argc < 3 || strcmp(argv[2], "latest") == 0) {
        uint64_t best_arr = 0;
        for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
            const sched_job_t *j = &g_sched.jobs[i];
            if (j->active && j->info.state != HAVEN_PROC_DONE) {
                if (idx < 0 || j->info.arrival_ms >= best_arr) {
                    idx = i;
                    best_arr = j->info.arrival_ms;
                }
            }
        }
        if (idx < 0) {
            printf("[sched] no active job to terminate\n");
            return 0;
        }
    } else {
        pid_t pid = 0;
        if (!parse_pid_arg(argv[2], &pid)) {
            fprintf(stderr, "Usage: sched kill [pid | latest | all]\n");
            return -1;
        }
        idx = find_job_by_pid(pid);
        if (idx < 0 || g_sched.jobs[idx].info.state == HAVEN_PROC_DONE) {
            fprintf(stderr, "sched: no active job with pid %d\n", (int)pid);
            return -1;
        }
    }

    sched_job_t *job = &g_sched.jobs[idx];
    if (send_group_signal(job, SIGTERM) != 0 && errno != ESRCH) {
        perror("kill");
        return -1;
    }
    (void)send_group_signal(job, SIGCONT);
    printf("[sched] sent SIGTERM to pid %d (%s)\n", (int)job->info.pid, job->info.name);
    return 0;
}

int sched_cmd_control(int argc, char **argv) {
    if (!g_sched.initialized) {
        fprintf(stderr, "sched: not initialized\n");
        return -1;
    }

    if (argc < 2) {
        fprintf(stderr, "Usage: sched <set rr [ms] | set priority [--non-preemptive] "
                        "[--no-aging] | set mlfq [ms] | pause <pid> | resume <pid> | "
                        "prio <pid> <0-99> | kill <pid> | show | stats>\n");
        return -1;
    }

    if (strcmp(argv[1], "show") == 0) {
        print_sched_show();
        return 0;
    }
    if (strcmp(argv[1], "stats") == 0) {
        print_sched_stats();
        return 0;
    }
    if (strcmp(argv[1], "pause") == 0) {
        return sched_ctrl_pause(argc, argv);
    }
    if (strcmp(argv[1], "resume") == 0) {
        return sched_ctrl_resume(argc, argv);
    }
    if (strcmp(argv[1], "prio") == 0) {
        return sched_ctrl_prio(argc, argv);
    }
    if (strcmp(argv[1], "kill") == 0) {
        return sched_ctrl_kill(argc, argv);
    }
    if (strcmp(argv[1], "set") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: sched set <rr [ms] | priority [...] | mlfq [ms]>\n");
            return -1;
        }

        if (strcmp(argv[2], "rr") == 0) {
            uint32_t q = HAVEN_DEFAULT_QUANTUM_MS;
            if (argc >= 4) {
                char *endp = NULL;
                long val = strtol(argv[3], &endp, 10);
                if (*endp != '\0' || val < (long)HAVEN_MIN_QUANTUM_MS ||
                    val > (long)HAVEN_MAX_QUANTUM_MS) {
                    fprintf(stderr, "sched: quantum must be %u..%u ms\n", HAVEN_MIN_QUANTUM_MS,
                            HAVEN_MAX_QUANTUM_MS);
                    return -1;
                }
                q = (uint32_t)val;
            }
            g_sched.policy.algo = HAVEN_ALGO_RR;
            g_sched.policy.quantum_ms = q;
        } else if (strcmp(argv[2], "priority") == 0) {
            bool preempt = true;
            bool aging = true;
            for (int i = 3; i < argc; i++) {
                if (strcmp(argv[i], "--non-preemptive") == 0) {
                    preempt = false;
                } else if (strcmp(argv[i], "--preemptive") == 0) {
                    preempt = true;
                } else if (strcmp(argv[i], "--no-aging") == 0) {
                    aging = false;
                } else {
                    fprintf(stderr, "sched: unknown priority option '%s'\n", argv[i]);
                    return -1;
                }
            }
            g_sched.policy.algo =
                preempt ? HAVEN_ALGO_PRIORITY_PREEMPT : HAVEN_ALGO_PRIORITY_NONPREEMPT;
            g_sched.policy.aging_enabled = aging;
            for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
                if (g_sched.jobs[i].active && g_sched.jobs[i].info.state == HAVEN_PROC_READY) {
                    g_sched.jobs[i].effective_prio = g_sched.jobs[i].info.priority;
                }
            }
        } else if (strcmp(argv[2], "mlfq") == 0) {
            uint32_t q = HAVEN_DEFAULT_QUANTUM_MS;
            if (argc >= 4) {
                char *endp = NULL;
                long val = strtol(argv[3], &endp, 10);
                if (*endp != '\0' || val < (long)HAVEN_MIN_QUANTUM_MS ||
                    val > (long)HAVEN_MAX_QUANTUM_MS) {
                    fprintf(stderr, "sched: base quantum must be %u..%u ms\n", HAVEN_MIN_QUANTUM_MS,
                            HAVEN_MAX_QUANTUM_MS);
                    return -1;
                }
                q = (uint32_t)val;
            }
            g_sched.policy.algo = HAVEN_ALGO_MLFQ;
            g_sched.policy.quantum_ms = q;
            g_sched.policy.last_boost_ms = now_ms();
        } else {
            fprintf(stderr, "sched: unknown algorithm '%s'\n", argv[2]);
            return -1;
        }

        policy_rebuild(&g_sched.policy, g_sched.jobs);
        sync_timer_arming();
        emit_sched_event("policy_change",
                         (g_sched.running_idx >= 0) ? &g_sched.jobs[g_sched.running_idx] : NULL);
        printf("[sched] switched to %s (quantum=%u ms)\n", policy_algo_name(g_sched.policy.algo),
               g_sched.policy.quantum_ms);
        return 0;
    }

    fprintf(stderr, "sched: unknown subcommand '%s'\n", argv[1]);
    return -1;
}

void sched_shutdown(void) {
    if (!g_sched.initialized) {
        return;
    }

    timer_arm(0);
    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        sched_job_t *j = &g_sched.jobs[i];
        if (j->active && j->info.state != HAVEN_PROC_DONE) {
            (void)send_group_signal(j, SIGCONT);
            (void)send_group_signal(j, SIGTERM);
        }
    }
    for (int i = 0; i < HAVEN_MAX_JOBS; i++) {
        sched_job_t *j = &g_sched.jobs[i];
        if (j->active && j->info.state != HAVEN_PROC_DONE) {
            pid_t w = waitpid(j->info.pid, NULL, WNOHANG);
            if (w == 0) {
                (void)send_group_signal(j, SIGKILL);
                (void)waitpid(j->info.pid, NULL, 0);
            }
            j->info.state = HAVEN_PROC_DONE;
        }
    }

    if (g_sched.timer_fd >= 0) {
        close(g_sched.timer_fd);
        g_sched.timer_fd = -1;
    }
    g_sched.running_idx = -1;
    g_sched.initialized = false;
}

size_t sched_get_jobs(haven_job_info_t *out, size_t max_out) {
    if (out == NULL || max_out == 0) {
        return 0;
    }
    size_t count = 0;
    for (int i = 0; i < HAVEN_MAX_JOBS && count < max_out; i++) {
        if (g_sched.jobs[i].active) {
            out[count++] = g_sched.jobs[i].info;
        }
    }
    return count;
}

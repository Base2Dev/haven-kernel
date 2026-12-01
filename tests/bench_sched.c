#include "sched/sched.h"
#include "haven_types.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

void haven_stub_set_quiet(int quiet);

static int g_sigchld_pipe[2] = {-1, -1};

static void sigchld_handler(int sig) {
    (void)sig;
    int saved = errno;
    char b = 1;
    (void)write(g_sigchld_pipe[1], &b, 1);
    errno = saved;
}

static void setup_sigchld(void) {
    assert(pipe(g_sigchld_pipe) == 0);
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(g_sigchld_pipe[i], F_GETFL, 0);
        fcntl(g_sigchld_pipe[i], F_SETFL, fl | O_NONBLOCK);
        fcntl(g_sigchld_pipe[i], F_SETFD, FD_CLOEXEC);
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    assert(sigaction(SIGCHLD, &sa, NULL) == 0);
}

static size_t active_jobs(void) {
    haven_job_info_t jobs[HAVEN_MAX_JOBS];
    size_t n = sched_get_jobs(jobs, HAVEN_MAX_JOBS);
    size_t act = 0;
    for (size_t i = 0; i < n; i++) {
        if (jobs[i].state != HAVEN_PROC_DONE) {
            act++;
        }
    }
    return act;
}

static void run_workload(const char *label, char **policy_cmd, int policy_argc) {
    int tfd = sched_init();
    assert(tfd >= 0);
    assert(sched_cmd_control(policy_argc, policy_cmd) == 0);

    /* Identical mixed workload: 5 CPU-bound + 3 short/IO jobs (Proposal Section 11.3) */
    char *cpu1[] = {"run", "-p", "5", "./build/cpu_burn", "400", NULL};
    char *cpu2[] = {"run", "-p", "4", "./build/cpu_burn", "400", NULL};
    char *cpu3[] = {"run", "-p", "6", "./build/cpu_burn", "400", NULL};
    char *cpu4[] = {"run", "-p", "5", "./build/cpu_burn", "400", NULL};
    char *cpu5[] = {"run", "-p", "7", "./build/cpu_burn", "400", NULL};
    char *io1[] = {"run", "-p", "1", "./build/io_burn", "3", "25", "20", NULL};
    char *io2[] = {"run", "-p", "2", "./build/io_burn", "3", "25", "20", NULL};
    char *io3[] = {"run", "-p", "3", "./build/io_burn", "3", "25", "20", NULL};

    assert(sched_cmd_run(5, cpu1) == 0);
    assert(sched_cmd_run(5, cpu2) == 0);
    assert(sched_cmd_run(5, cpu3) == 0);
    assert(sched_cmd_run(5, cpu4) == 0);
    assert(sched_cmd_run(5, cpu5) == 0);
    assert(sched_cmd_run(6, io1) == 0);
    assert(sched_cmd_run(6, io2) == 0);
    assert(sched_cmd_run(6, io3) == 0);

    struct pollfd pfds[2];
    pfds[0].fd = g_sigchld_pipe[0];
    pfds[0].events = POLLIN;
    pfds[1].fd = tfd;
    pfds[1].events = POLLIN;

    while (active_jobs() > 0) {
        int rc = poll(pfds, 2, 1000);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if ((pfds[0].revents & POLLIN) != 0) {
            char b[64];
            while (read(g_sigchld_pipe[0], b, sizeof(b)) > 0) {
            }
            for (;;) {
                int st = 0;
                pid_t pid = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED);
                if (pid <= 0) {
                    break;
                }
                sched_on_proc_state_change(pid, st);
            }
        }
        if ((pfds[1].revents & POLLIN) != 0) {
            sched_on_timer_tick();
        }
    }

    printf("\n=== Benchmark Result: %s ===\n", label);
    char *stats_cmd[] = {"sched", "stats", NULL};
    (void)sched_cmd_control(2, stats_cmd);
    sched_shutdown();
}

int main(void) {
    haven_stub_set_quiet(1);
    setup_sigchld();

    char *rr_cmd[] = {"sched", "set", "rr", "100", NULL};
    char *prio_cmd[] = {"sched", "set", "priority", NULL};
    char *mlfq_cmd[] = {"sched", "set", "mlfq", "60", NULL};

    run_workload("Round Robin (100 ms)", rr_cmd, 4);
    run_workload("Priority (Preemptive + Aging)", prio_cmd, 3);
    run_workload("MLFQ (Base 60 ms)", mlfq_cmd, 4);

    close(g_sigchld_pipe[0]);
    close(g_sigchld_pipe[1]);
    return 0;
}

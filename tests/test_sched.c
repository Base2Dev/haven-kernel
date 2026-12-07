#include "sched/sched.h"
#include "haven_types.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

void haven_stub_set_quiet(int quiet);
unsigned long haven_stub_event_count(void);

static int g_sigchld_pipe[2] = {-1, -1};

static void sigchld_handler(int sig) {
    (void)sig;
    int saved_errno = errno;
    char b = 1;
    (void)write(g_sigchld_pipe[1], &b, 1);
    errno = saved_errno;
}

static int setup_sigchld_pipe(void) {
    if (pipe(g_sigchld_pipe) != 0) {
        perror("pipe");
        return -1;
    }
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
    if (sigaction(SIGCHLD, &sa, NULL) != 0) {
        perror("sigaction");
        return -1;
    }
    return 0;
}

static size_t count_active_jobs(void) {
    haven_job_info_t jobs[HAVEN_MAX_JOBS];
    size_t n = sched_get_jobs(jobs, HAVEN_MAX_JOBS);
    size_t active = 0;
    for (size_t i = 0; i < n; i++) {
        if (jobs[i].state != HAVEN_PROC_DONE) {
            active++;
        }
    }
    return active;
}

static void drain_sigchld_pipe(void) {
    char buf[64];
    while (read(g_sigchld_pipe[0], buf, sizeof(buf)) > 0) {
    }
    for (;;) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED);
        if (pid <= 0) {
            break;
        }
        sched_on_proc_state_change(pid, status);
    }
}

static void run_event_loop_until_done(int timer_fd, bool switch_midrun) {
    struct pollfd pfds[2];
    pfds[0].fd = g_sigchld_pipe[0];
    pfds[0].events = POLLIN;
    pfds[1].fd = timer_fd;
    pfds[1].events = POLLIN;

    int ticks = 0;
    bool switched = false;

    while (count_active_jobs() > 0) {
        int rc = poll(pfds, 2, 1000);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            break;
        }
        if ((pfds[0].revents & POLLIN) != 0) {
            drain_sigchld_pipe();
        }
        if ((pfds[1].revents & POLLIN) != 0) {
            sched_on_timer_tick();
            ticks++;
            if (switch_midrun && !switched && ticks == 3) {
                char *cmd[] = {"sched", "set", "priority", NULL};
                assert(sched_cmd_control(3, cmd) == 0);
                switched = true;
            }
        }
    }
}

int main(void) {
    printf("[test_sched] Starting standalone scheduler test...\n");
    haven_stub_set_quiet(0);

    assert(setup_sigchld_pipe() == 0);
    int timer_fd = sched_init();
    assert(timer_fd >= 0);

    /* 1. Test Round Robin + live switch to Priority */
    char *set_rr[] = {"sched", "set", "rr", "80", NULL};
    assert(sched_cmd_control(4, set_rr) == 0);

    char *job1[] = {"run", "-p", "5", "./build/cpu_burn", "350", NULL};
    char *job2[] = {"run", "-p", "1", "./build/cpu_burn", "350", NULL};
    char *job3[] = {"run", "-p", "3", "./build/cpu_burn", "350", NULL};
    assert(sched_cmd_run(5, job1) == 0);
    assert(sched_cmd_run(5, job2) == 0);
    assert(sched_cmd_run(5, job3) == 0);

    run_event_loop_until_done(timer_fd, true);

    haven_job_info_t done_jobs[HAVEN_MAX_JOBS];
    size_t n_done = sched_get_jobs(done_jobs, HAVEN_MAX_JOBS);
    assert(n_done == 3);
    for (size_t i = 0; i < n_done; i++) {
        assert(done_jobs[i].state == HAVEN_PROC_DONE);
        assert(done_jobs[i].context_switches >= 1);
        assert(done_jobs[i].turnaround_ms > 0);
    }

    char *show_cmd[] = {"sched", "show", NULL};
    char *stats_cmd[] = {"sched", "stats", NULL};
    assert(sched_cmd_control(2, show_cmd) == 0);
    assert(sched_cmd_control(2, stats_cmd) == 0);

    /* 2. Test MLFQ policy with mixed CPU and IO jobs */
    char *set_mlfq[] = {"sched", "set", "mlfq", "60", NULL};
    assert(sched_cmd_control(4, set_mlfq) == 0);

    char *job4[] = {"run", "./build/cpu_burn", "250", NULL};
    char *job5[] = {"run", "./build/io_burn", "3", "25", "20", NULL};
    assert(sched_cmd_run(3, job4) == 0);
    assert(sched_cmd_run(6, job5) == 0);

    run_event_loop_until_done(timer_fd, false);
    assert(sched_cmd_control(2, stats_cmd) == 0);

    /* 3. Verify invalid CLI commands are rejected cleanly */
    char *bad_rr[] = {"sched", "set", "rr", "999999", NULL};
    assert(sched_cmd_control(4, bad_rr) != 0);
    char *bad_run[] = {"run", "-p", "200", "./build/cpu_burn", NULL};
    assert(sched_cmd_run(4, bad_run) != 0);
    char *empty_prio[] = {"run", "-p", "", "./build/cpu_burn", NULL};
    assert(sched_cmd_run(4, empty_prio) != 0);

    /* 4. Non-preemptive priority must not preempt running low-priority job */
    char *set_np[] = {"sched", "set", "priority", "--non-preemptive", "--no-aging", NULL};
    assert(sched_cmd_control(5, set_np) == 0);
    char *np_low[] = {"run", "-p", "10", "./build/cpu_burn", "120", NULL};
    char *np_high[] = {"run", "-p", "1", "./build/cpu_burn", "60", NULL};
    assert(sched_cmd_run(5, np_low) == 0);
    struct pollfd pfd_sig = {.fd = g_sigchld_pipe[0], .events = POLLIN, .revents = 0};
    if (poll(&pfd_sig, 1, 40) > 0) {
        drain_sigchld_pipe();
    }
    assert(sched_cmd_run(5, np_high) == 0);
    run_event_loop_until_done(timer_fd, false);

    n_done = sched_get_jobs(done_jobs, HAVEN_MAX_JOBS);
    assert(n_done >= 7);
    assert(done_jobs[n_done - 2].priority == 10);
    assert(done_jobs[n_done - 1].priority == 1);
    assert(done_jobs[n_done - 2].finish_ms <= done_jobs[n_done - 1].finish_ms);

    /* 5. External SIGTSTP -> STOPPED -> SIGCONT -> DONE */
    assert(sched_cmd_control(4, set_rr) == 0);
    char *ext_job[] = {"run", "./build/cpu_burn", "180", NULL};
    assert(sched_cmd_run(2, ext_job) == 0);
    for (int i = 0; i < 5; i++) {
        if (poll(&pfd_sig, 1, 20) > 0) {
            drain_sigchld_pipe();
        }
    }
    n_done = sched_get_jobs(done_jobs, HAVEN_MAX_JOBS);
    pid_t ext_pid = done_jobs[n_done - 1].pid;
    assert(kill(-ext_pid, SIGTSTP) == 0);
    for (int i = 0; i < 5; i++) {
        if (poll(&pfd_sig, 1, 20) > 0) {
            drain_sigchld_pipe();
        }
    }
    n_done = sched_get_jobs(done_jobs, HAVEN_MAX_JOBS);
    assert(done_jobs[n_done - 1].state == HAVEN_PROC_STOPPED);
    assert(kill(-ext_pid, SIGCONT) == 0);
    run_event_loop_until_done(timer_fd, false);

    /* 6. Burst-spawn 8 concurrent jobs (regression for initial SIGSTOP/WIFSTOPPED race) */
    for (int k = 0; k < 8; k++) {
        char pstr[8];
        snprintf(pstr, sizeof(pstr), "%d", (k % 5) + 1);
        char *burst[] = {"run", "-p", pstr, "./build/cpu_burn", "80", NULL};
        assert(sched_cmd_run(5, burst) == 0);
    }
    run_event_loop_until_done(timer_fd, false);

    /* 7. Live job controls: sched pause / resume / prio / kill */
    char *ctrl_j1[] = {"run", "-p", "6", "./build/cpu_burn", "4000", NULL};
    char *ctrl_j2[] = {"run", "-p", "8", "./build/cpu_burn", "4000", NULL};
    assert(sched_cmd_run(5, ctrl_j1) == 0);
    assert(sched_cmd_run(5, ctrl_j2) == 0);
    for (int i = 0; i < 4; i++) {
        if (poll(&pfd_sig, 1, 15) > 0) {
            drain_sigchld_pipe();
        }
    }
    n_done = sched_get_jobs(done_jobs, HAVEN_MAX_JOBS);
    pid_t cpid1 = done_jobs[n_done - 2].pid;
    pid_t cpid2 = done_jobs[n_done - 1].pid;
    char pid1_str[16], pid2_str[16];
    snprintf(pid1_str, sizeof(pid1_str), "%d", (int)cpid1);
    snprintf(pid2_str, sizeof(pid2_str), "%d", (int)cpid2);

    char *pause_cmd[] = {"sched", "pause", pid1_str, NULL};
    assert(sched_cmd_control(3, pause_cmd) == 0);
    n_done = sched_get_jobs(done_jobs, HAVEN_MAX_JOBS);
    bool saw_stopped = false;
    for (size_t i = 0; i < n_done; i++) {
        if (done_jobs[i].pid == cpid1) {
            assert(done_jobs[i].state == HAVEN_PROC_STOPPED);
            saw_stopped = true;
        }
    }
    assert(saw_stopped);

    char *prio_cmd[] = {"sched", "prio", pid2_str, "1", NULL};
    assert(sched_cmd_control(4, prio_cmd) == 0);
    n_done = sched_get_jobs(done_jobs, HAVEN_MAX_JOBS);
    for (size_t i = 0; i < n_done; i++) {
        if (done_jobs[i].pid == cpid2) {
            assert(done_jobs[i].priority == 1);
        }
    }

    char *resume_cmd[] = {"sched", "resume", pid1_str, NULL};
    assert(sched_cmd_control(3, resume_cmd) == 0);

    char *kill1_cmd[] = {"sched", "kill", pid1_str, NULL};
    char *kill2_cmd[] = {"sched", "kill", pid2_str, NULL};
    assert(sched_cmd_control(3, kill1_cmd) == 0);
    assert(sched_cmd_control(3, kill2_cmd) == 0);
    run_event_loop_until_done(timer_fd, false);

    /* Confirm no zombie children remain */
    assert(waitpid(-1, NULL, WNOHANG) <= 0);

    assert(haven_stub_event_count() > 0);
    sched_shutdown();
    close(g_sigchld_pipe[0]);
    close(g_sigchld_pipe[1]);

    printf("[test_sched] All scheduler checks passed!\n");
    return 0;
}

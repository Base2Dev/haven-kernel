#include "clean/clean.h"
#include "events.h"
#include "haven_types.h"
#include "module_api.h"
#include "sched/sched.h"
#include "undo/undo.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void haven_stub_set_quarantine_dir(const char *dir);
void haven_stub_set_quiet(int quiet);
unsigned long haven_stub_event_count(void);
unsigned long haven_stub_quarantine_count(void);

static int g_sigchld_pipe[2] = {-1, -1};

static void sigchld_handler(int sig) {
    (void)sig;
    int saved = errno;
    char b = 1;
    (void)write(g_sigchld_pipe[1], &b, 1);
    errno = saved;
}

/*
 * Integration smoke test simulating Developer A's shell poll() loop invoking
 * both Developer B modules (sched + smartclean) inside a single long-lived process.
 */
int main(void) {
    printf("[test_integration_smoke] Simulating Dev A shell + Dev B sched/clean...\n");
    haven_stub_set_quiet(1);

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

    int tfd = sched_init();
    assert(tfd >= 0);

    /* Launch 2 jobs via scheduler while also running smartclean in-process */
    char *j1[] = {"run", "-p", "2", "./build/cpu_burn", "220", NULL};
    char *j2[] = {"run", "-p", "4", "./build/io_burn", "2", "20", "15", NULL};
    assert(sched_cmd_run(5, j1) == 0);
    assert(sched_cmd_run(6, j2) == 0);

    /* Prepare seeded directory and quarantine dir */
    char root_tpl[] = "/tmp/haven_int_root_XXXXXX";
    char *root = mkdtemp(root_tpl);
    assert(root != NULL);

    char qdir_tpl[] = "/tmp/haven_int_q_XXXXXX";
    char *qdir = mkdtemp(qdir_tpl);
    assert(qdir != NULL);
    haven_stub_set_quarantine_dir(qdir);

    char ftmp[512];
    snprintf(ftmp, sizeof(ftmp), "%s/cache.tmp", root);
    int fd = open(ftmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    assert(write(fd, "junk", 4) == 4);
    close(fd);

    char *sc_argv[] = {"smartclean", "--apply", "--yes", "--show-recent", "--no-refs", root, NULL};
    assert(smartclean_cmd_main(6, sc_argv) == 0);
    assert(haven_stub_quarantine_count() == 1);

    /* Run Dev A's poll() loop until scheduled jobs finish */
    struct pollfd pfds[2];
    pfds[0].fd = g_sigchld_pipe[0];
    pfds[0].events = POLLIN;
    pfds[1].fd = tfd;
    pfds[1].events = POLLIN;

    for (;;) {
        haven_job_info_t jobs[HAVEN_MAX_JOBS];
        size_t n = sched_get_jobs(jobs, HAVEN_MAX_JOBS);
        size_t active = 0;
        for (size_t i = 0; i < n; i++) {
            if (jobs[i].state != HAVEN_PROC_DONE) {
                active++;
            }
        }
        if (active == 0) {
            break;
        }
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
                pid_t p = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED);
                if (p <= 0) {
                    break;
                }
                sched_on_proc_state_change(p, st);
            }
        }
        if ((pfds[1].revents & POLLIN) != 0) {
            sched_on_timer_tick();
        }
    }

    assert(haven_stub_event_count() > 0);

    /* Confirm zero zombie processes remain */
    int st = 0;
    pid_t zombie = waitpid(-1, &st, WNOHANG);
    assert(zombie <= 0);

    sched_shutdown();
    close(g_sigchld_pipe[0]);
    close(g_sigchld_pipe[1]);

    rmdir(root);
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", qdir);
    (void)system(cmd);

    printf("[test_integration_smoke] Passed end-to-end Dev A <-> Dev B smoke test!\n");
    return 0;
}

#include "tui/tui_state.h"

#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/*
 * tests/test_tui.c — Event-Driven TUI State Model & Live ncurses PTY Tests
 */

static void test_state_events_and_gantt(void) {
    tui_state_t st;
    tui_state_init(&st);
    st.gantt_last_sec = 1000;

    /* Spawn two jobs and dispatch/preempt via JSON events */
    tui_state_apply_event(&st, "{\"t\":1000.100,\"seq\":1,\"type\":\"proc\",\"action\":\"spawn\","
                               "\"pid\":4121,\"name\":\"cpu_burn\",\"prio\":2,\"state\":\"ready\","
                               "\"cpu_ms\":0,\"waiting_ms\":0,\"turnaround_ms\":0}");
    tui_state_apply_event(&st, "{\"t\":1000.200,\"seq\":2,\"type\":\"proc\",\"action\":\"spawn\","
                               "\"pid\":4122,\"name\":\"sort_job\",\"prio\":1,\"state\":\"ready\","
                               "\"cpu_ms\":0,\"waiting_ms\":0,\"turnaround_ms\":0}");

    assert(st.proc_count == 2);
    assert(strcmp(st.procs[0].state, "READY") == 0);
    assert(strcmp(st.procs[1].state, "READY") == 0);

    tui_state_apply_event(&st,
                          "{\"t\":1001.000,\"seq\":3,\"type\":\"sched\",\"action\":\"dispatch\","
                          "\"pid\":4121,\"algo\":\"priority\",\"queue\":[4122],"
                          "\"quantum_ms\":100,\"cpu_ms\":50,\"switches\":1}");
    assert(strcmp(st.algo, "priority") == 0);
    assert(st.switches == 1);
    assert(st.running_pid == 4121);
    assert(strcmp(st.procs[0].state, "RUN") == 0);
    assert(st.procs[0].gantt[TUI_GANTT_COLS - 1] == '#');

    /* Advance 2 seconds: running proc should record '#' and ready proc '.' */
    tui_state_advance_time(&st, 1003);
    assert(st.procs[0].gantt[TUI_GANTT_COLS - 1] == '#');
    assert(st.procs[0].gantt[TUI_GANTT_COLS - 2] == '#');
    assert(st.procs[1].gantt[TUI_GANTT_COLS - 1] == '.');

    /* Preempt 4121, complete 4121 */
    tui_state_apply_event(&st,
                          "{\"t\":1003.100,\"seq\":4,\"type\":\"sched\",\"action\":\"preempt\","
                          "\"pid\":4121,\"algo\":\"rr\",\"queue\":[4122,4121],"
                          "\"quantum_ms\":80,\"cpu_ms\":120,\"switches\":2}");
    assert(strcmp(st.procs[0].state, "READY") == 0);
    assert(st.quantum_ms == 80);

    tui_state_apply_event(&st, "{\"t\":1003.500,\"seq\":5,\"type\":\"proc\",\"action\":\"exit\","
                               "\"pid\":4121,\"name\":\"cpu_burn\",\"prio\":2,\"state\":\"done\","
                               "\"cpu_ms\":150,\"waiting_ms\":20,\"turnaround_ms\":3400}");
    assert(strcmp(st.procs[0].state, "DONE") == 0);

    /* Quarantine / restore events update storage counter */
    assert(st.quarantine_items == 0);
    tui_state_apply_event(&st,
                          "{\"t\":1004.000,\"seq\":6,\"type\":\"fs\",\"action\":\"quarantine\","
                          "\"path\":\"/tmp/a\",\"bytes\":123,\"qid\":\"1004_a\"}");
    assert(st.quarantine_items == 1);
    tui_state_apply_event(&st, "{\"t\":1005.000,\"seq\":7,\"type\":\"fs\",\"action\":\"restore\","
                               "\"path\":\"/tmp/a\",\"bytes\":123,\"qid\":\"1004_a\"}");
    assert(st.quarantine_items == 0);

    /* Output scrollback */
    tui_state_append_output(&st, "line1\nline2\nline3\n");
    assert(st.out_count == 3);
    tui_state_scroll(&st, 2);
    assert(st.out_scroll == 2);
    tui_state_scroll(&st, -5);
    assert(st.out_scroll == 0);

    tui_state_free(&st);
    printf("  [PASS] TUI event parsing, 30s Gantt timeline, fs counters & scrollback\n");
}

typedef struct {
    char data[65536];
    size_t len;
} pty_acc_t;

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool pty_drain_until(int master_fd, pty_acc_t *acc, const char *needle, int timeout_ms) {
    if (strstr(acc->data, needle) != NULL) {
        return true;
    }
    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;

    for (;;) {
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            break;
        }
        int rem = (int)(deadline - now);
        struct pollfd pfd = {.fd = master_fd, .events = POLLIN, .revents = 0};
        int rc = poll(&pfd, 1, rem > 50 ? 50 : rem);
        if (rc > 0 && (pfd.revents & POLLIN) != 0) {
            char tmp[2048];
            ssize_t r = read(master_fd, tmp, sizeof(tmp));
            if (r > 0) {
                size_t cn = (size_t)r;
                if (acc->len + cn >= sizeof(acc->data)) {
                    size_t keep = sizeof(acc->data) / 2;
                    memmove(acc->data, acc->data + acc->len - keep, keep);
                    acc->len = keep;
                }
                if (acc->len + cn < sizeof(acc->data)) {
                    memcpy(acc->data + acc->len, tmp, cn);
                    acc->len += cn;
                    acc->data[acc->len] = '\0';
                    if (strstr(acc->data, needle) != NULL) {
                        return true;
                    }
                }
            }
        }
    }
    fprintf(stderr, "[test_tui] timeout waiting for '%s'; last 400 bytes:\n%s\n", needle,
            (acc->len > 400) ? (acc->data + acc->len - 400) : acc->data);
    return false;
}

static void write_str(int fd, const char *s) {
    size_t len = strlen(s);
    assert(write(fd, s, len) == (ssize_t)len);
}

static void test_interactive_ncurses_pty(void) {
    if (access("./build/haven", X_OK) != 0) {
        printf("  [SKIP] ./build/haven not built yet for live PTY TUI test\n");
        return;
    }

    int master = posix_openpt(O_RDWR | O_NOCTTY);
    assert(master >= 0);
    assert(grantpt(master) == 0 && unlockpt(master) == 0);
    char *sname = ptsname(master);
    assert(sname != NULL);

    struct winsize ws = {.ws_row = 28, .ws_col = 90, .ws_xpixel = 0, .ws_ypixel = 0};
    assert(ioctl(master, TIOCSWINSZ, &ws) == 0);

    char bg_root_tpl[] = "/tmp/haven_tui_bg_XXXXXX";
    char *bg_root = mkdtemp(bg_root_tpl);
    assert(bg_root != NULL);
    char bg_q_tpl[] = "/tmp/haven_tui_q_XXXXXX";
    char *bg_q = mkdtemp(bg_q_tpl);
    assert(bg_q != NULL);
    char bg_tmp[512];
    snprintf(bg_tmp, sizeof(bg_tmp), "%s/stale.tmp", bg_root);
    int bfd = open(bg_tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(bfd >= 0 && write(bfd, "junk", 4) == 4);
    close(bfd);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setsid();
        int slave = open(sname, O_RDWR);
        assert(slave >= 0);
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        close(slave);
        close(master);
        setenv("TERM", "xterm-256color", 1);
        setenv("HAVEN_NO_SOCK", "1", 1);
        setenv("HAVEN_QUARANTINE_DIR", bg_q, 1);
        execl("./build/haven", "haven", NULL);
        _exit(127);
    }

    pty_acc_t acc;
    memset(&acc, 0, sizeof(acc));

    assert(pty_drain_until(master, &acc, "Scheduler:", 3000));
    assert(pty_drain_until(master, &acc, "Process queue", 2000));
    assert(pty_drain_until(master, &acc, "Gantt (last 30 s)", 2000));

    /* Test resize (SIGWINCH) */
    ws.ws_row = 32;
    ws.ws_col = 100;
    assert(ioctl(master, TIOCSWINSZ, &ws) == 0);
    (void)kill(pid, SIGWINCH);

    /* Run a builtin inside TUI and verify output appears without leaving TUI */
    write_str(master, "sched set rr 90\n");
    assert(pty_drain_until(master, &acc, "switched to rr", 3000));

    /* Run `ls` inside TUI and verify items appear in the TUI output panel without suspending */
    write_str(master, "ls\n");
    assert(pty_drain_until(master, &acc, "shell", 3000));

    /* Verify `cd /tmp` updates the prompt inside the TUI to show `/tmp>` */
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "cd /tmp\n");
    assert(pty_drain_until(master, &acc, "/tmp>", 3000));

    /* Verify `nano` exits back to TUI immediately on Ctrl+X without pausing for Enter */
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "nano /tmp/haven_test_nano_noop.txt\n");
    assert(pty_drain_until(master, &acc, "GNU nano", 3000));
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "\x18"); /* Ctrl+X */
    assert(pty_drain_until(master, &acc, "haven:/tmp>", 3000));

    /* Simple scheduler commands inside TUI */
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "mlfq 70\n");
    assert(pty_drain_until(master, &acc, "MLFQ", 3000));
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "stats\n");
    assert(pty_drain_until(master, &acc, "Scheduler Statistics", 3000));

    /* Background scan & clean inside TUI without freezing */
    char cmd_buf[640];
    acc.len = 0;
    acc.data[0] = '\0';
    snprintf(cmd_buf, sizeof(cmd_buf), "clean %s recent\n", bg_root);
    write_str(master, cmd_buf);
    assert(pty_drain_until(master, &acc, "SmartClean complete:", 4000));
    assert(pty_drain_until(master, &acc, "[bg] Done:", 4000));

    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "restore\n");
    assert(pty_drain_until(master, &acc, "Restored:", 3000));

    /* Choice-based setup menu via 'menu': open -> pick 8 (Scheduler) -> pick 2 (RR 60ms) */
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "menu\n");
    assert(pty_drain_until(master, &acc, "Haven Setup & Actions", 3000));
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "8");
    assert(pty_drain_until(master, &acc, "Choose Scheduler Policy", 3000));
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "2");
    assert(pty_drain_until(master, &acc, "switched to rr (quantum=60 ms)", 3000));

    /* Shell Engine submenu via 'menu' -> pick 2 (Shell Engine) -> pick 1 (demo shell) */
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "menu\n");
    assert(pty_drain_until(master, &acc, "Shell Engine", 3000));
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "2");
    assert(pty_drain_until(master, &acc, "Run Complete Shell Engine Demo", 3000));
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "1");
    assert(pty_drain_until(master, &acc, "Completed pipes, redirection", 4000));

    /* Showcase demo via 'demo all': dummy CPU+IO processes + background SmartClean sandbox */
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "demo all\n");
    assert(pty_drain_until(master, &acc, "cpu_burn", 4000));
    assert(pty_drain_until(master, &acc, "[bg] Done: demo clean", 5000));
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "purge\n");
    assert(pty_drain_until(master, &acc, "Purged", 3000));

    /* Toggle to plain mode via `tui off`, verify plain prompt, then `tui on`, then `exit` */
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "tui off\n");
    assert(pty_drain_until(master, &acc, "haven:/tmp> ", 3000));
    acc.len = 0;
    acc.data[0] = '\0';
    write_str(master, "tui on\n");
    assert(pty_drain_until(master, &acc, "Process queue", 3000));
    write_str(master, "exit 0\n");

    /* Wait up to 2s for clean exit without risking orphaned child processes */
    int st = 0;
    bool exited = false;
    for (int i = 0; i < 80; i++) {
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            exited = true;
            break;
        }
        struct pollfd dummy = {.fd = -1, .events = 0, .revents = 0};
        (void)poll(&dummy, 0, 25);
    }
    if (!exited) {
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, &st, 0);
        assert(0 && "haven did not exit cleanly after exit 0");
    }
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    close(master);

    unlink(bg_tmp);
    rmdir(bg_root);
    char rm_cmd[600];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf %s", bg_q);
    (void)system(rm_cmd);

    printf("  [PASS] Interactive ncurses PTY (panels, SIGWINCH, tui off/on, clean exit)\n");
}

int main(void) {
    printf("[test_tui] Running TUI state & PTY integration tests...\n");
    test_state_events_and_gantt();
    test_interactive_ncurses_pty();
    printf("[test_tui] All TUI tests passed!\n");
    return 0;
}

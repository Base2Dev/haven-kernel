#include "shell/bg_tasks.h"
#include "clean/clean.h"
#include "shell/event_bus.h"
#include "tui/tui.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BG_LINE_BUF_SZ 4096

typedef struct {
    bool active;
    pid_t pid;
    int out_fd;
    int evt_fd;
    bool exited;
    int exit_code;
    char label[128];
    char out_buf[BG_LINE_BUF_SZ];
    size_t out_len;
    char evt_buf[BG_LINE_BUF_SZ];
    size_t evt_len;
} bg_task_t;

static bg_task_t g_bg[HAVEN_BG_TASKS_MAX];

static void set_nonblock_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void emit_user_line(const char *line) {
    if (line == NULL || line[0] == '\0') {
        return;
    }
    if (tui_is_active()) {
        tui_log_line(line);
    } else {
        printf("%s\n", line);
        fflush(stdout);
    }
}

static void finish_slot_if_ready(bg_task_t *t) {
    if (!t->active || !t->exited || t->out_fd >= 0 || t->evt_fd >= 0) {
        return;
    }
    char msg[192];
    if (t->exit_code == 0) {
        snprintf(msg, sizeof(msg), "[bg] Done: %s", t->label);
    } else {
        snprintf(msg, sizeof(msg), "[bg] Failed (%d): %s", t->exit_code, t->label);
    }
    emit_user_line(msg);
    memset(t, 0, sizeof(*t));
    t->out_fd = -1;
    t->evt_fd = -1;
}

static void process_line_buffer(char *buf, size_t *len_io, bool flush_tail, bool is_evt) {
    size_t len = *len_io;
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n') {
            buf[i] = '\0';
            if (i > start && buf[i - 1] == '\r') {
                buf[i - 1] = '\0';
            }
            if (is_evt) {
                event_bus_forward_json_line(buf + start);
            } else {
                emit_user_line(buf + start);
            }
            start = i + 1;
        }
    }

    if (start > 0) {
        size_t rem = len - start;
        if (rem > 0) {
            memmove(buf, buf + start, rem);
        }
        len = rem;
    }

    if (flush_tail && len > 0) {
        buf[len] = '\0';
        if (is_evt) {
            event_bus_forward_json_line(buf);
        } else {
            emit_user_line(buf);
        }
        len = 0;
    } else if (len >= BG_LINE_BUF_SZ - 1) {
        buf[len] = '\0';
        if (is_evt) {
            event_bus_forward_json_line(buf);
        } else {
            emit_user_line(buf);
        }
        len = 0;
    }

    *len_io = len;
}

static void drain_pipe_fd(bg_task_t *t, bool is_evt) {
    int *fdp = is_evt ? &t->evt_fd : &t->out_fd;
    char *buf = is_evt ? t->evt_buf : t->out_buf;
    size_t *lenp = is_evt ? &t->evt_len : &t->out_len;

    if (*fdp < 0) {
        return;
    }

    for (;;) {
        if (*lenp >= BG_LINE_BUF_SZ - 1) {
            process_line_buffer(buf, lenp, true, is_evt);
        }
        ssize_t r = read(*fdp, buf + *lenp, (BG_LINE_BUF_SZ - 1) - *lenp);
        if (r > 0) {
            *lenp += (size_t)r;
            process_line_buffer(buf, lenp, false, is_evt);
        } else if (r == 0) {
            process_line_buffer(buf, lenp, true, is_evt);
            close(*fdp);
            *fdp = -1;
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            process_line_buffer(buf, lenp, true, is_evt);
            close(*fdp);
            *fdp = -1;
            break;
        }
    }
}

int bg_tasks_start_smartclean(const char *label, int argc, char **argv) {
    int slot = -1;
    for (int i = 0; i < HAVEN_BG_TASKS_MAX; i++) {
        if (!g_bg[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        emit_user_line("[bg] Too many background tasks running; wait for one to finish.");
        return -1;
    }

    int out_pipe[2] = {-1, -1};
    int evt_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) {
        perror("pipe");
        return -1;
    }
    if (pipe(evt_pipe) != 0) {
        perror("pipe");
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }

    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(evt_pipe[0]);
        close(evt_pipe[1]);
        return -1;
    }

    if (pid == 0) {
        close(out_pipe[0]);
        close(evt_pipe[0]);

        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        (void)dup2(out_pipe[1], STDOUT_FILENO);
        (void)dup2(out_pipe[1], STDERR_FILENO);
        close(out_pipe[1]);

        signal(SIGINT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        signal(SIGWINCH, SIG_DFL);
        signal(SIGPIPE, SIG_IGN);

        event_bus_set_child_pipe(evt_pipe[1]);
        int rc = smartclean_cmd_main(argc, argv);
        fflush(NULL);
        close(evt_pipe[1]);
        _exit(rc == 0 ? 0 : 1);
    }

    close(out_pipe[1]);
    close(evt_pipe[1]);
    set_nonblock_cloexec(out_pipe[0]);
    set_nonblock_cloexec(evt_pipe[0]);

    bg_task_t *t = &g_bg[slot];
    memset(t, 0, sizeof(*t));
    t->active = true;
    t->pid = pid;
    t->out_fd = out_pipe[0];
    t->evt_fd = evt_pipe[0];
    t->exited = false;
    t->exit_code = 0;
    snprintf(t->label, sizeof(t->label), "%.*s", (int)(sizeof(t->label) - 1),
             (label != NULL) ? label : "smartclean");

    char msg[192];
    snprintf(msg, sizeof(msg), "[bg] Started: %s (running in background)", t->label);
    emit_user_line(msg);
    return 0;
}

static void write_demo_file(const char *path, const char *data, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd >= 0) {
        size_t len = strlen(data);
        if (len > 0) {
            (void)write(fd, data, len);
        }
        close(fd);
    }
}

static int run_clean_demo_flow(void) {
    char dir_tpl[] = "/tmp/haven_demo_XXXXXX";
    char *dir = mkdtemp(dir_tpl);
    if (dir == NULL) {
        perror("mkdtemp");
        return -1;
    }

    char p_tmp[512], p_zero[512], p_dup1[512], p_dup2[512], p_env[512], p_sh[512], p_lock[512];
    snprintf(p_tmp, sizeof(p_tmp), "%s/old_build.tmp", dir);
    snprintf(p_zero, sizeof(p_zero), "%s/empty_cache.dat", dir);
    snprintf(p_dup1, sizeof(p_dup1), "%s/report_orig.txt", dir);
    snprintf(p_dup2, sizeof(p_dup2), "%s/report_copy.txt", dir);
    snprintf(p_env, sizeof(p_env), "%s/.env.demo", dir);
    snprintf(p_sh, sizeof(p_sh), "%s/run_helper.sh", dir);
    snprintf(p_lock, sizeof(p_lock), "%s/active_lock.tmp", dir);

    write_demo_file(p_tmp, "temporary build artifact", 0644);
    write_demo_file(p_zero, "", 0644);
    write_demo_file(p_dup1, "identical demo payload for sha256 check", 0644);
    write_demo_file(p_dup2, "identical demo payload for sha256 check", 0644);
    write_demo_file(p_env, "API_SECRET=demo_value\n", 0600);
    write_demo_file(p_sh, "#!/bin/sh\necho demo\n", 0755);
    write_demo_file(p_lock, "held open by worker", 0644);

    /* Keep active_lock.tmp open so SmartClean's /proc check marks it BLOCKED */
    int lock_fd = open(p_lock, O_RDONLY);

    char *dry_argv[] = {"smartclean", "--dry-run", "--show-recent", "--no-refs", dir, NULL};
    (void)smartclean_cmd_main(5, dry_argv);

    char *apply_argv[] = {"smartclean",    "--apply",   "--yes", "--summary",
                          "--show-recent", "--no-refs", dir,     NULL};
    int rc = smartclean_cmd_main(7, apply_argv);

    if (lock_fd >= 0) {
        close(lock_fd);
    }
    unlink(p_lock);
    unlink(p_dup1);
    unlink(p_dup2);
    unlink(p_env);
    unlink(p_sh);
    rmdir(dir);

    printf("[demo] Quarantined SAFE files (skipped BLOCKED/SENSITIVE/CAUTION). Try 'trash', "
           "'restore', or 'purge'.\n");
    fflush(stdout);
    return rc;
}

int bg_tasks_start_clean_demo(void) {
    int slot = -1;
    for (int i = 0; i < HAVEN_BG_TASKS_MAX; i++) {
        if (!g_bg[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        emit_user_line("[bg] Too many background tasks running; wait for one to finish.");
        return -1;
    }

    int out_pipe[2] = {-1, -1};
    int evt_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) {
        perror("pipe");
        return -1;
    }
    if (pipe(evt_pipe) != 0) {
        perror("pipe");
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }

    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(evt_pipe[0]);
        close(evt_pipe[1]);
        return -1;
    }

    if (pid == 0) {
        close(out_pipe[0]);
        close(evt_pipe[0]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        (void)dup2(out_pipe[1], STDOUT_FILENO);
        (void)dup2(out_pipe[1], STDERR_FILENO);
        close(out_pipe[1]);

        signal(SIGINT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        signal(SIGWINCH, SIG_DFL);
        signal(SIGPIPE, SIG_IGN);

        event_bus_set_child_pipe(evt_pipe[1]);
        int rc = run_clean_demo_flow();
        fflush(NULL);
        close(evt_pipe[1]);
        _exit(rc == 0 ? 0 : 1);
    }

    close(out_pipe[1]);
    close(evt_pipe[1]);
    set_nonblock_cloexec(out_pipe[0]);
    set_nonblock_cloexec(evt_pipe[0]);

    bg_task_t *t = &g_bg[slot];
    memset(t, 0, sizeof(*t));
    t->active = true;
    t->pid = pid;
    t->out_fd = out_pipe[0];
    t->evt_fd = evt_pipe[0];
    t->exited = false;
    t->exit_code = 0;
    snprintf(t->label, sizeof(t->label), "demo clean");

    emit_user_line("[bg] Started: demo clean (running in background)");
    return 0;
}

bool bg_tasks_has_active(void) {
    for (int i = 0; i < HAVEN_BG_TASKS_MAX; i++) {
        if (g_bg[i].active) {
            return true;
        }
    }
    return false;
}

size_t bg_tasks_fill_pollfds(struct pollfd *pfds, size_t max_pfds, int *slot_map,
                             bool *is_evt_map) {
    size_t added = 0;
    for (int i = 0; i < HAVEN_BG_TASKS_MAX; i++) {
        if (!g_bg[i].active) {
            continue;
        }
        if (g_bg[i].evt_fd >= 0 && added < max_pfds) {
            pfds[added].fd = g_bg[i].evt_fd;
            pfds[added].events = POLLIN;
            pfds[added].revents = 0;
            slot_map[added] = i;
            is_evt_map[added] = true;
            added++;
        }
        if (g_bg[i].out_fd >= 0 && added < max_pfds) {
            pfds[added].fd = g_bg[i].out_fd;
            pfds[added].events = POLLIN;
            pfds[added].revents = 0;
            slot_map[added] = i;
            is_evt_map[added] = false;
            added++;
        }
    }
    return added;
}

void bg_tasks_handle_poll_events(const struct pollfd *pfds, size_t count, const int *slot_map,
                                 const bool *is_evt_map) {
    for (size_t k = 0; k < count; k++) {
        if ((pfds[k].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
            continue;
        }
        int slot = slot_map[k];
        if (slot < 0 || slot >= HAVEN_BG_TASKS_MAX || !g_bg[slot].active) {
            continue;
        }
        drain_pipe_fd(&g_bg[slot], is_evt_map[k]);
        finish_slot_if_ready(&g_bg[slot]);
    }
}

bool bg_tasks_on_pid_exit(pid_t pid, int wait_status) {
    for (int i = 0; i < HAVEN_BG_TASKS_MAX; i++) {
        if (g_bg[i].active && g_bg[i].pid == pid) {
            if (WIFEXITED(wait_status) || WIFSIGNALED(wait_status)) {
                g_bg[i].exited = true;
                g_bg[i].exit_code = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : 128;
                finish_slot_if_ready(&g_bg[i]);
            }
            return true;
        }
    }
    return false;
}

void bg_tasks_shutdown(void) {
    for (int i = 0; i < HAVEN_BG_TASKS_MAX; i++) {
        if (!g_bg[i].active) {
            continue;
        }
        if (g_bg[i].out_fd >= 0) {
            close(g_bg[i].out_fd);
            g_bg[i].out_fd = -1;
        }
        if (g_bg[i].evt_fd >= 0) {
            close(g_bg[i].evt_fd);
            g_bg[i].evt_fd = -1;
        }
        if (!g_bg[i].exited && g_bg[i].pid > 0) {
            (void)kill(g_bg[i].pid, SIGTERM);
            (void)waitpid(g_bg[i].pid, NULL, 0);
        }
        memset(&g_bg[i], 0, sizeof(g_bg[i]));
        g_bg[i].out_fd = -1;
        g_bg[i].evt_fd = -1;
    }
}

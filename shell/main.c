#include "shell/builtins.h"
#include "shell/bg_tasks.h"
#include "shell/event_bus.h"
#include "shell/executor.h"
#include "shell/jobs.h"
#include "shell/parser.h"
#include "sched/sched.h"
#include "tui/tui.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * shell/main.c — Haven Kernel Core Entry Point & Single-Threaded poll() Loop
 *
 * Responsibility:
 *   Owns main(), terminal job-control initialization, the SIGCHLD and SIGWINCH
 *   self-pipes, and the single-threaded poll() event loop multiplexing:
 *     1. STDIN_FILENO (non-blocking TUI input or plain-mode buffered reads)
 *     2. SIGCHLD self-pipe (routes child exits/stops to jobs.c and sched.c)
 *     3. SIGWINCH self-pipe (triggers ncurses resize + redraw)
 *     4. Scheduler timerfd (calls sched_on_timer_tick() at quantum boundaries)
 *     5. Event bus Unix socket (accepts dashboard clients on /tmp/haven.sock)
 */

static int g_sigchld_pipe[2] = {-1, -1};
static int g_sigwinch_pipe[2] = {-1, -1};

static void sigchld_handler(int sig) {
    (void)sig;
    int saved_errno = errno;
    char byte = 1;
    (void)write(g_sigchld_pipe[1], &byte, 1);
    errno = saved_errno;
}

static void sigwinch_handler(int sig) {
    (void)sig;
    int saved_errno = errno;
    char byte = 1;
    (void)write(g_sigwinch_pipe[1], &byte, 1);
    errno = saved_errno;
}

static int setup_signal_pipe(int pfd[2], int sig, void (*handler)(int)) {
    if (pipe(pfd) != 0) {
        perror("pipe");
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(pfd[i], F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(pfd[i], F_SETFL, fl | O_NONBLOCK);
        }
        (void)fcntl(pfd[i], F_SETFD, FD_CLOEXEC);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    if (sigaction(sig, &sa, NULL) != 0) {
        perror("sigaction");
        return -1;
    }
    return 0;
}

static pid_t init_shell_terminal(bool interactive) {
    if (!interactive) {
        return getpgrp();
    }

    /* Wait until we are the foreground process group if attached to a controlling tty */
    while (tcgetpgrp(STDIN_FILENO) > 0 && tcgetpgrp(STDIN_FILENO) != getpgrp()) {
        kill(-getpgrp(), SIGTTIN);
    }

    /* Ignore job-control and interrupt signals in the shell itself */
    signal(SIGINT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);

    pid_t shell_pgid = getpid();
    if (setpgid(shell_pgid, shell_pgid) != 0 && errno != EPERM) {
        perror("setpgid");
    }
    (void)tcsetpgrp(STDIN_FILENO, shell_pgid);
    return shell_pgid;
}

static void print_prompt(bool interactive) {
    if (!interactive || tui_is_active()) {
        return;
    }
    char prompt[128];
    builtins_format_prompt(prompt, sizeof(prompt));
    printf("%s", prompt);
    fflush(stdout);
}

static const char *cmd_basename(const char *path) {
    if (path == NULL) {
        return "";
    }
    const char *slash = strrchr(path, '/');
    return (slash != NULL) ? slash + 1 : path;
}

static bool has_stdin_redir(const haven_cmd_t *cmd) {
    for (int i = 0; i < cmd->redir_count; i++) {
        if (cmd->redirs[i].type == REDIR_IN) {
            return true;
        }
    }
    return false;
}

static bool is_interactive_external_cmd(const char *name) {
    static const char *const interactive_cmds[] = {
        "vi",   "vim",    "nvim",    "nano", "emacs", "less",    "more",  "man",   "top",  "htop",
        "btop", "watch",  "gdb",     "lldb", "ssh",   "sudo",    "su",    "bash",  "sh",   "zsh",
        "fish", "python", "python3", "node", "irb",   "sqlite3", "clear", "reset", "tmux", "screen",
    };
    for (size_t i = 0; i < sizeof(interactive_cmds) / sizeof(interactive_cmds[0]); i++) {
        if (strcmp(name, interactive_cmds[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_stdin_filter_cmd(const char *name) {
    static const char *const filters[] = {
        "cat", "grep", "sort", "wc", "tr", "sed", "awk", "head", "tail", "tee",
    };
    for (size_t i = 0; i < sizeof(filters) / sizeof(filters[0]); i++) {
        if (strcmp(name, filters[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool needs_interactive_tty(const haven_pipeline_t *p) {
    if (p->background) {
        return false;
    }
    if (p->cmd_count == 1 && builtins_is_builtin(p->cmds[0].argv[0])) {
        const char *name = p->cmds[0].argv[0];
        if (strcmp(name, "fg") == 0) {
            return true;
        }
        if (strcmp(name, "smartclean") == 0) {
            bool has_apply = false;
            bool has_yes = false;
            for (int i = 1; i < p->cmds[0].argc; i++) {
                if (strcmp(p->cmds[0].argv[i], "--apply") == 0) {
                    has_apply = true;
                } else if (strcmp(p->cmds[0].argv[i], "--yes") == 0) {
                    has_yes = true;
                }
            }
            return has_apply && !has_yes;
        }
        return false;
    }

    for (int i = 0; i < p->cmd_count; i++) {
        const char *base = cmd_basename(p->cmds[i].argv[0]);
        if (is_interactive_external_cmd(base)) {
            return true;
        }
    }

    /* Bare `cat` (with no file args and no `<` redirect) reads interactive keyboard stdin */
    if (p->cmd_count == 1 && p->cmds[0].argc == 1 && !has_stdin_redir(&p->cmds[0])) {
        const char *base = cmd_basename(p->cmds[0].argv[0]);
        if (is_stdin_filter_cmd(base)) {
            return true;
        }
    }

    return false;
}

static int process_command_line(const char *line, int last_status, bool interactive) {
    builtins_history_add(line);

    haven_pipeline_t pipeline;
    char errbuf[256];
    if (parser_parse(line, last_status, &pipeline, errbuf, sizeof(errbuf)) != 0) {
        if (tui_is_active()) {
            char msg[300];
            snprintf(msg, sizeof(msg), "haven: %s", errbuf);
            tui_log_line(msg);
        } else {
            fprintf(stderr, "haven: %s\n", errbuf);
        }
        return 2;
    }
    if (pipeline.cmd_count == 0) {
        parser_free_pipeline(&pipeline);
        return last_status;
    }

    int rc;
    if (tui_is_active()) {
        const char *first_cmd = pipeline.cmds[0].argv[0];
        bool is_tui_or_exit = (pipeline.cmd_count == 1 && !pipeline.background &&
                               (strcmp(first_cmd, "tui") == 0 || strcmp(first_cmd, "exit") == 0 ||
                                strcmp(first_cmd, "menu") == 0 || strcmp(first_cmd, "setup") == 0));

        if (is_tui_or_exit) {
            rc = executor_run(&pipeline, last_status, interactive);
        } else if (needs_interactive_tty(&pipeline)) {
            /* Pause for Enter only after smartclean --apply report; editors/pagers return at once
             */
            bool wait_key = (strcmp(first_cmd, "smartclean") == 0);
            tui_suspend();
            rc = executor_run(&pipeline, last_status, interactive);
            tui_resume(wait_key);
        } else {
            tui_capture_begin(line);
            rc = executor_run(&pipeline, last_status, interactive);
            tui_capture_end();
        }
    } else {
        rc = executor_run(&pipeline, last_status, interactive);
    }

    parser_free_pipeline(&pipeline);
    return rc;
}

static void drain_pipe(int fd) {
    char buf[64];
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
}

int main(int argc, char **argv) {
    bool plain_flag = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--plain") == 0) {
            plain_flag = true;
        }
    }

    bool interactive = isatty(STDIN_FILENO) != 0;
    bool start_tui = interactive && (isatty(STDOUT_FILENO) != 0) && !plain_flag;
    signal(SIGPIPE, SIG_IGN);

    pid_t shell_pgid = init_shell_terminal(interactive);

    if (setup_signal_pipe(g_sigchld_pipe, SIGCHLD, sigchld_handler) != 0) {
        return 1;
    }
    int bus_fd = event_bus_init();
    int timer_fd = sched_init();
    if (timer_fd < 0) {
        fprintf(stderr, "haven: failed to initialize scheduler timerfd\n");
        event_bus_shutdown();
        return 1;
    }

    jobs_init(g_sigchld_pipe[0], timer_fd, interactive ? STDIN_FILENO : -1, shell_pgid,
              interactive);
    tui_init(start_tui);

    /* Install SIGWINCH self-pipe after tui_init() so initscr() does not overwrite our handler */
    if (setup_signal_pipe(g_sigwinch_pipe, SIGWINCH, sigwinch_handler) != 0) {
        tui_shutdown();
        sched_shutdown();
        event_bus_shutdown();
        close(g_sigchld_pipe[0]);
        close(g_sigchld_pipe[1]);
        return 1;
    }

    char line_buf[8192];
    size_t line_len = 0;
    bool stdin_eof = false;
    int last_status = 0;
    int exit_code = 0;

    print_prompt(interactive);

    while (!builtins_should_exit(&exit_code)) {
        if (stdin_eof && line_len == 0 && !bg_tasks_has_active()) {
            break;
        }

        /* Process any complete lines already buffered (e.g. from plain-mode read before tui on) */
        char *nl = memchr(line_buf, '\n', line_len);
        if (nl != NULL) {
            size_t cmd_len = (size_t)(nl - line_buf);
            char *cmd = malloc(cmd_len + 1);
            if (cmd != NULL) {
                memcpy(cmd, line_buf, cmd_len);
                cmd[cmd_len] = '\0';
            }
            size_t rem = line_len - (cmd_len + 1);
            if (rem > 0) {
                memmove(line_buf, nl + 1, rem);
            }
            line_len = rem;

            if (cmd != NULL) {
                last_status = process_command_line(cmd, last_status, interactive);
                free(cmd);
            }
            jobs_drain_sigchld();
            jobs_notify_and_reap();
            if (builtins_should_exit(&exit_code)) {
                break;
            }
            if (memchr(line_buf, '\n', line_len) == NULL && !stdin_eof && !tui_is_active()) {
                print_prompt(interactive);
            }
            continue;
        }

        struct pollfd pfds[5 + (HAVEN_BG_TASKS_MAX * 2)];
        nfds_t nfds = 0;
        int in_idx = -1, sig_idx = -1, win_idx = -1, tmr_idx = -1, bus_idx = -1;

        if (!stdin_eof) {
            in_idx = (int)nfds;
            pfds[nfds].fd = STDIN_FILENO;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        sig_idx = (int)nfds;
        pfds[nfds].fd = g_sigchld_pipe[0];
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        win_idx = (int)nfds;
        pfds[nfds].fd = g_sigwinch_pipe[0];
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        tmr_idx = (int)nfds;
        pfds[nfds].fd = timer_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        bus_fd = event_bus_listen_fd();
        if (bus_fd >= 0) {
            bus_idx = (int)nfds;
            pfds[nfds].fd = bus_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        size_t bg_start = (size_t)nfds;
        int bg_slot_map[HAVEN_BG_TASKS_MAX * 2];
        bool bg_is_evt[HAVEN_BG_TASKS_MAX * 2];
        size_t bg_nfds =
            bg_tasks_fill_pollfds(&pfds[bg_start], HAVEN_BG_TASKS_MAX * 2, bg_slot_map, bg_is_evt);
        nfds += (nfds_t)bg_nfds;

        int timeout_ms = (tui_is_active() || bg_nfds > 0) ? 500 : -1;
        int rc = poll(pfds, nfds, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                jobs_drain_sigchld();
                jobs_notify_and_reap();
                continue;
            }
            perror("poll");
            break;
        }

        if (bg_nfds > 0) {
            bg_tasks_handle_poll_events(&pfds[bg_start], bg_nfds, bg_slot_map, bg_is_evt);
        }

        if (sig_idx >= 0 && (pfds[sig_idx].revents & POLLIN) != 0) {
            jobs_drain_sigchld();
            if (jobs_notify_and_reap() && line_len == 0 && !stdin_eof) {
                print_prompt(interactive);
            }
        }
        if (win_idx >= 0 && (pfds[win_idx].revents & POLLIN) != 0) {
            drain_pipe(g_sigwinch_pipe[0]);
            tui_on_resize();
        }
        if (tmr_idx >= 0 && (pfds[tmr_idx].revents & POLLIN) != 0) {
            sched_on_timer_tick();
        }
        if (bus_idx >= 0 && (pfds[bus_idx].revents & POLLIN) != 0) {
            event_bus_accept_pending();
        }

        if (in_idx >= 0 && (pfds[in_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
            if (tui_is_active()) {
                bool got_cmd = false;
                while (tui_is_active() && !builtins_should_exit(&exit_code)) {
                    char cmd[1024];
                    int in_rc = tui_poll_input(cmd, sizeof(cmd));
                    if (in_rc < 0) {
                        stdin_eof = true;
                        break;
                    }
                    if (in_rc == 0) {
                        break;
                    }
                    got_cmd = true;
                    bool was_tui = tui_is_active();
                    last_status = process_command_line(cmd, last_status, interactive);
                    jobs_drain_sigchld();
                    jobs_notify_and_reap();
                    if (was_tui && !tui_is_active() && !builtins_should_exit(&exit_code)) {
                        print_prompt(interactive);
                        break;
                    }
                }
                if (!got_cmd && (pfds[in_idx].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
                    stdin_eof = true;
                }
            } else {
                if (line_len >= sizeof(line_buf) - 1) {
                    fprintf(stderr, "haven: input line too long (max %zu bytes)\n",
                            sizeof(line_buf) - 1);
                    line_len = 0;
                }
                ssize_t r =
                    read(STDIN_FILENO, line_buf + line_len, sizeof(line_buf) - 1 - line_len);
                if (r > 0) {
                    line_len += (size_t)r;
                    line_buf[line_len] = '\0';
                } else if (r == 0) {
                    stdin_eof = true;
                    if (line_len > 0) {
                        line_buf[line_len] = '\0';
                        last_status = process_command_line(line_buf, last_status, interactive);
                        line_len = 0;
                    }
                    if (interactive) {
                        printf("\n");
                    }
                } else if (errno != EINTR && errno != EAGAIN) {
                    stdin_eof = true;
                }
            }
        }

        tui_tick_and_render();
    }

    int final_code = builtins_should_exit(&exit_code) ? exit_code : last_status;
    tui_shutdown();
    bg_tasks_shutdown();
    jobs_shutdown();
    sched_shutdown();
    event_bus_shutdown();
    builtins_history_free();
    close(g_sigchld_pipe[0]);
    close(g_sigchld_pipe[1]);
    close(g_sigwinch_pipe[0]);
    close(g_sigwinch_pipe[1]);
    return final_code;
}

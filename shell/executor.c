#include "shell/executor.h"
#include "shell/builtins.h"
#include "shell/event_bus.h"
#include "shell/jobs.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * shell/executor.c — Process Creation, Pipes, Redirections & Builtin Execution
 */

static int open_redir_fd(const haven_redir_t *r) {
    switch (r->type) {
    case REDIR_IN:
        return open(r->path, O_RDONLY);
    case REDIR_OUT_TRUNC:
        return open(r->path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    case REDIR_OUT_APP:
        return open(r->path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    case REDIR_ERR_TRUNC:
        return open(r->path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    default:
        errno = EINVAL;
        return -1;
    }
}

static int target_fd_for_redir(haven_redir_type_t type) {
    switch (type) {
    case REDIR_IN:
        return STDIN_FILENO;
    case REDIR_OUT_TRUNC:
    case REDIR_OUT_APP:
        return STDOUT_FILENO;
    case REDIR_ERR_TRUNC:
        return STDERR_FILENO;
    default:
        return -1;
    }
}

static int apply_redirections(const haven_cmd_t *cmd) {
    for (int i = 0; i < cmd->redir_count; i++) {
        int dst_fd = target_fd_for_redir(cmd->redirs[i].type);
        int fd = open_redir_fd(&cmd->redirs[i]);
        if (fd < 0) {
            fprintf(stderr, "haven: %s: %s\n", cmd->redirs[i].path, strerror(errno));
            return -1;
        }
        if (fd != dst_fd) {
            if (dup2(fd, dst_fd) < 0) {
                perror("dup2");
                close(fd);
                return -1;
            }
            close(fd);
        }
    }
    return 0;
}

static int run_single_builtin(const haven_cmd_t *cmd, int last_status) {
    int saved_fds[3] = {-1, -1, -1};
    bool need_restore = (cmd->redir_count > 0);

    if (need_restore) {
        for (int fd = 0; fd < 3; fd++) {
            saved_fds[fd] = dup(fd);
            if (saved_fds[fd] < 0) {
                perror("dup");
                for (int k = 0; k < fd; k++) {
                    close(saved_fds[k]);
                }
                return 1;
            }
        }
        if (apply_redirections(cmd) != 0) {
            for (int fd = 0; fd < 3; fd++) {
                dup2(saved_fds[fd], fd);
                close(saved_fds[fd]);
            }
            return 1;
        }
    }

    int rc = builtins_run(cmd->argc, cmd->argv, last_status);
    fflush(stdout);
    fflush(stderr);

    if (need_restore) {
        for (int fd = 0; fd < 3; fd++) {
            (void)dup2(saved_fds[fd], fd);
            close(saved_fds[fd]);
        }
    }
    return rc;
}

static void reset_child_signals(void) {
    signal(SIGINT, SIG_DFL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
}

static void emit_exec_event(const haven_pipeline_t *pipeline, pid_t pgid) {
    char esc_cmd[512];
    char payload[768];
    haven_json_escape(esc_cmd, sizeof(esc_cmd),
                      (pipeline->raw_line != NULL) ? pipeline->raw_line : "");
    snprintf(payload, sizeof(payload), "\"pgid\":%d,\"stages\":%d,\"bg\":%s,\"cmd\":\"%s\"",
             (int)pgid, pipeline->cmd_count, pipeline->background ? "true" : "false", esc_cmd);
    haven_emit_event(HAVEN_EVT_SHELL, "exec", payload);
}

int executor_run(const haven_pipeline_t *pipeline, int last_status, bool interactive) {
    if (pipeline == NULL || pipeline->cmd_count <= 0) {
        return last_status;
    }

    /* Single foreground builtin executes in-process so cd/exit/fg/bg/sched mutate shell state */
    if (pipeline->cmd_count == 1 && !pipeline->background &&
        builtins_is_builtin(pipeline->cmds[0].argv[0])) {
        char esc_cmd[512];
        char payload[640];
        haven_json_escape(esc_cmd, sizeof(esc_cmd),
                          (pipeline->raw_line != NULL) ? pipeline->raw_line : "");
        snprintf(payload, sizeof(payload), "\"cmd\":\"%s\"", esc_cmd);
        haven_emit_event(HAVEN_EVT_SHELL, "builtin", payload);
        return run_single_builtin(&pipeline->cmds[0], last_status);
    }

    int n = pipeline->cmd_count;
    if (n > HAVEN_MAX_JOB_PROCS) {
        fprintf(stderr, "haven: pipeline exceeds max %d stages\n", HAVEN_MAX_JOB_PROCS);
        return 1;
    }

    pid_t pids[HAVEN_MAX_JOB_PROCS];
    pid_t pgid = 0;
    int prev_read_fd = -1;

    fflush(NULL);

    for (int i = 0; i < n; i++) {
        int pipe_fds[2] = {-1, -1};
        if (i + 1 < n) {
            if (pipe(pipe_fds) != 0) {
                perror("pipe");
                if (prev_read_fd >= 0) {
                    close(prev_read_fd);
                }
                return 1;
            }
        }

        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            if (prev_read_fd >= 0) {
                close(prev_read_fd);
            }
            if (pipe_fds[0] >= 0) {
                close(pipe_fds[0]);
                close(pipe_fds[1]);
            }
            return 1;
        }

        if (pid == 0) {
            /* Child process */
            pid_t target_pgid = (pgid == 0) ? getpid() : pgid;
            (void)setpgid(0, target_pgid);
            if (interactive && !pipeline->background) {
                (void)tcsetpgrp(STDIN_FILENO, target_pgid);
            }
            reset_child_signals();

            if (prev_read_fd >= 0) {
                if (dup2(prev_read_fd, STDIN_FILENO) < 0) {
                    perror("dup2");
                    _exit(1);
                }
                close(prev_read_fd);
            }
            if (pipe_fds[1] >= 0) {
                if (dup2(pipe_fds[1], STDOUT_FILENO) < 0) {
                    perror("dup2");
                    _exit(1);
                }
                close(pipe_fds[1]);
            }
            if (pipe_fds[0] >= 0) {
                close(pipe_fds[0]);
            }

            const haven_cmd_t *cmd = &pipeline->cmds[i];
            if (apply_redirections(cmd) != 0) {
                _exit(1);
            }

            if (builtins_is_builtin(cmd->argv[0])) {
                int brc = builtins_run(cmd->argc, cmd->argv, last_status);
                fflush(NULL);
                _exit(brc);
            }

            execvp(cmd->argv[0], cmd->argv);
            fprintf(stderr, "haven: %s: %s\n", cmd->argv[0], strerror(errno));
            _exit((errno == ENOENT) ? 127 : 126);
        }

        /* Parent process */
        if (pgid == 0) {
            pgid = pid;
        }
        (void)setpgid(pid, pgid);
        pids[i] = pid;

        if (prev_read_fd >= 0) {
            close(prev_read_fd);
        }
        if (pipe_fds[1] >= 0) {
            close(pipe_fds[1]);
        }
        prev_read_fd = pipe_fds[0];
    }

    int job_id = jobs_add(pgid, pids, n, pipeline->raw_line, !pipeline->background);
    if (job_id < 0) {
        fprintf(stderr, "haven: job table full\n");
        return 1;
    }

    emit_exec_event(pipeline, pgid);

    if (pipeline->background) {
        printf("[%d] %d\n", job_id, (int)pids[n - 1]);
        fflush(stdout);
        return 0;
    }

    return jobs_wait_foreground(job_id);
}

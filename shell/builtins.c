#include "shell/builtins.h"
#include "shell/bg_tasks.h"
#include "shell/executor.h"
#include "shell/jobs.h"
#include "shell/parser.h"
#include "clean/clean.h"
#include "sched/sched.h"
#include "tui/tui.h"
#include "undo/undo.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * shell/builtins.c — Builtin Command Dispatch & History Management
 */

#define HAVEN_HISTORY_MAX 500

static char *g_history[HAVEN_HISTORY_MAX];
static size_t g_history_count = 0;
static size_t g_history_total = 0;
static bool g_exit_requested = false;
static int g_exit_code = 0;

void builtins_history_add(const char *line) {
    if (line == NULL) {
        return;
    }
    const char *p = line;
    while (*p == ' ' || *p == '\t' || *p == '\n') {
        p++;
    }
    if (*p == '\0') {
        return;
    }

    char *copy = strdup(line);
    if (copy == NULL) {
        return;
    }
    size_t len = strlen(copy);
    while (len > 0 && (copy[len - 1] == '\n' || copy[len - 1] == '\r')) {
        copy[--len] = '\0';
    }

    if (g_history_count < HAVEN_HISTORY_MAX) {
        g_history[g_history_count++] = copy;
    } else {
        free(g_history[0]);
        memmove(&g_history[0], &g_history[1], (HAVEN_HISTORY_MAX - 1) * sizeof(char *));
        g_history[HAVEN_HISTORY_MAX - 1] = copy;
    }
    g_history_total++;
}

size_t builtins_history_count(void) {
    return g_history_count;
}

const char *builtins_history_at(size_t idx) {
    if (idx >= g_history_count) {
        return NULL;
    }
    return g_history[idx];
}

void builtins_history_free(void) {
    for (size_t i = 0; i < g_history_count; i++) {
        free(g_history[i]);
        g_history[i] = NULL;
    }
    g_history_count = 0;
    g_history_total = 0;
}

bool builtins_should_exit(int *exit_code_out) {
    if (exit_code_out != NULL) {
        *exit_code_out = g_exit_code;
    }
    return g_exit_requested;
}

void builtins_format_prompt(char *out, size_t out_sz) {
    if (out == NULL || out_sz == 0) {
        return;
    }
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        snprintf(out, out_sz, "haven> ");
        return;
    }

    const char *home = getenv("HOME");
    char display[4096];
    if (home != NULL && home[0] != '\0') {
        size_t hlen = strlen(home);
        if (strcmp(cwd, home) == 0) {
            snprintf(display, sizeof(display), "~");
        } else if (strncmp(cwd, home, hlen) == 0 && cwd[hlen] == '/') {
            snprintf(display, sizeof(display), "~%s", cwd + hlen);
        } else {
            snprintf(display, sizeof(display), "%s", cwd);
        }
    } else {
        snprintf(display, sizeof(display), "%s", cwd);
    }

    size_t dlen = strlen(display);
    if (dlen <= 28) {
        snprintf(out, out_sz, "haven:%s> ", display);
        return;
    }

    /* Keep the last two path components when path is deep so current dir is always clear */
    const char *tail = display + dlen;
    int slashes = 0;
    while (tail > display) {
        tail--;
        if (*tail == '/') {
            slashes++;
            if (slashes == 2) {
                break;
            }
        }
    }
    if (slashes < 2 || strlen(tail) > 28) {
        const char *last = strrchr(display, '/');
        tail = (last != NULL) ? last : display;
    }
    snprintf(out, out_sz, "haven:...%s> ", tail);
}

static int cmd_cd(int argc, char **argv) {
    const char *target = NULL;
    bool print_dir = false;

    if (argc < 2) {
        target = getenv("HOME");
        if (target == NULL) {
            fprintf(stderr, "cd: HOME not set\n");
            return 1;
        }
    } else if (strcmp(argv[1], "-") == 0) {
        target = getenv("OLDPWD");
        if (target == NULL) {
            fprintf(stderr, "cd: OLDPWD not set\n");
            return 1;
        }
        print_dir = true;
    } else if (argc > 2) {
        fprintf(stderr, "cd: too many arguments\n");
        return 1;
    } else {
        target = argv[1];
    }

    char old_cwd[4096];
    if (getcwd(old_cwd, sizeof(old_cwd)) == NULL) {
        old_cwd[0] = '\0';
    }

    if (chdir(target) != 0) {
        fprintf(stderr, "cd: %s: %s\n", target, strerror(errno));
        return 1;
    }

    if (old_cwd[0] != '\0') {
        setenv("OLDPWD", old_cwd, 1);
    }
    char new_cwd[4096];
    if (getcwd(new_cwd, sizeof(new_cwd)) != NULL) {
        setenv("PWD", new_cwd, 1);
        if (print_dir) {
            printf("%s\n", new_cwd);
        }
    }
    return 0;
}

static int cmd_exit(int argc, char **argv, int last_status) {
    int code = last_status;
    if (argc >= 2) {
        char *endp = NULL;
        long v = strtol(argv[1], &endp, 10);
        if (argv[1][0] == '\0' || *endp != '\0') {
            fprintf(stderr, "exit: %s: numeric argument required\n", argv[1]);
            code = 2;
        } else {
            code = (int)(v & 0xff);
        }
    }
    g_exit_requested = true;
    g_exit_code = code;
    return code;
}

static int parse_signal_arg(const char *arg) {
    const char *s = (arg[0] == '-') ? arg + 1 : arg;
    if (s[0] == '\0') {
        return -1;
    }
    if (isdigit((unsigned char)s[0])) {
        char *endp = NULL;
        long v = strtol(s, &endp, 10);
        return (*endp == '\0' && v >= 0 && v < 64) ? (int)v : -1;
    }
    if (strcmp(s, "TERM") == 0 || strcmp(s, "SIGTERM") == 0)
        return SIGTERM;
    if (strcmp(s, "KILL") == 0 || strcmp(s, "SIGKILL") == 0)
        return SIGKILL;
    if (strcmp(s, "INT") == 0 || strcmp(s, "SIGINT") == 0)
        return SIGINT;
    if (strcmp(s, "STOP") == 0 || strcmp(s, "SIGSTOP") == 0)
        return SIGSTOP;
    if (strcmp(s, "TSTP") == 0 || strcmp(s, "SIGTSTP") == 0)
        return SIGTSTP;
    if (strcmp(s, "CONT") == 0 || strcmp(s, "SIGCONT") == 0)
        return SIGCONT;
    if (strcmp(s, "HUP") == 0 || strcmp(s, "SIGHUP") == 0)
        return SIGHUP;
    return -1;
}

static int cmd_kill(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: kill [-SIGNAL] <pid | %%job>\n");
        return 1;
    }
    int sig = SIGTERM;
    int idx = 1;
    if (argv[1][0] == '-' && argv[1][1] != '\0') {
        sig = parse_signal_arg(argv[1]);
        if (sig < 0) {
            fprintf(stderr, "kill: unknown signal '%s'\n", argv[1]);
            return 1;
        }
        idx = 2;
    }
    if (idx >= argc) {
        fprintf(stderr, "Usage: kill [-SIGNAL] <pid | %%job>\n");
        return 1;
    }
    int rc = 0;
    for (; idx < argc; idx++) {
        if (jobs_send_signal(argv[idx], sig) != 0) {
            rc = 1;
        }
    }
    return rc;
}

static int cmd_history(void) {
    size_t base_num =
        (g_history_total >= g_history_count) ? (g_history_total - g_history_count + 1) : 1;
    for (size_t i = 0; i < g_history_count; i++) {
        printf("%5zu  %s\n", base_num + i, g_history[i]);
    }
    return 0;
}

static int cmd_help(void) {
    printf("Haven Kernel — Quick Commands\n"
           "  Storage Cleanup (runs in background):\n"
           "    scan [dir|cache|downloads|tmp]   Preview reclaimable space safely\n"
           "    clean [dir|cache|downloads|tmp]  Safely quarantine SAFE junk (omits OS/active)\n"
           "    trash                            List quarantined files\n"
           "    restore [id]                     Undo last cleanup/rm/mv\n"
           "    purge [days]                     Permanently free quarantined space\n"
           "  CPU Scheduler:\n"
           "    run [-p 0-99] <cmd...>           Launch job under scheduler\n"
           "    rr [ms] | prio | mlfq [ms]       Switch scheduling algorithm\n"
           "    pause [pid] | resume [pid|all]   Pause / resume scheduled job(s)\n"
           "    setprio <pid|lowest> <0-99>      Change a job's priority live\n"
           "    queue | stats                    Show job queue / scheduler metrics\n"
           "  Shell, TUI & Web Dashboard:\n"
           "    demo [all|shell|sched|clean|undo|cpu|io]  Showcase any module live\n"
           "    dash                             Start / check Web Dashboard (:8080)\n"
           "    menu / setup  (or F3)            Interactive choice-based menu\n"
           "    cd, jobs, fg, bg, kill, rm, mv, history, tui [on|off], help, exit\n"
           "  Advanced flags: smartclean --help, sched <set|show|stats>, undo --help\n");
    return 0;
}

void builtins_print_help(void) {
    (void)cmd_help();
}

static bool resolve_clean_shortcut(const char *arg, char *out, size_t out_sz, bool *force_recent) {
    const char *home = getenv("HOME");
    if (arg == NULL || strcmp(arg, ".") == 0) {
        snprintf(out, out_sz, ".");
        return true;
    }
    if (strcmp(arg, "cache") == 0) {
        if (home == NULL || home[0] == '\0') {
            fprintf(stderr, "clean: HOME is not set\n");
            return false;
        }
        snprintf(out, out_sz, "%s/.cache", home);
        return true;
    }
    if (strcmp(arg, "downloads") == 0 || strcmp(arg, "dl") == 0) {
        if (home == NULL || home[0] == '\0') {
            fprintf(stderr, "clean: HOME is not set\n");
            return false;
        }
        snprintf(out, out_sz, "%s/Downloads", home);
        return true;
    }
    if (strcmp(arg, "tmp") == 0) {
        snprintf(out, out_sz, "/tmp");
        if (force_recent != NULL) {
            *force_recent = true;
        }
        return true;
    }
    snprintf(out, out_sz, "%.*s", (int)(out_sz - 1), arg);
    return true;
}

static int cmd_simple_clean(int argc, char **argv, bool apply_mode) {
    const char *raw_target = NULL;
    bool show_recent = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--recent") == 0 || strcmp(argv[i], "recent") == 0) {
            show_recent = true;
        } else if (raw_target == NULL) {
            raw_target = argv[i];
        } else {
            fprintf(stderr, "Usage: %s [dir | cache | downloads | tmp] [recent]\n", argv[0]);
            return 1;
        }
    }

    char target_path[4096];
    if (!resolve_clean_shortcut(raw_target, target_path, sizeof(target_path), &show_recent)) {
        return 1;
    }

    char *sc_argv[10];
    int sc_argc = 0;
    sc_argv[sc_argc++] = "smartclean";
    sc_argv[sc_argc++] = apply_mode ? "--apply" : "--dry-run";
    if (apply_mode) {
        sc_argv[sc_argc++] = "--yes";
    }
    sc_argv[sc_argc++] = "--summary";
    sc_argv[sc_argc++] = "--no-refs";
    if (show_recent) {
        sc_argv[sc_argc++] = "--show-recent";
    }
    sc_argv[sc_argc++] = target_path;
    sc_argv[sc_argc] = NULL;

    char label[160];
    snprintf(label, sizeof(label), "%s %s", apply_mode ? "clean" : "scan",
             (raw_target != NULL) ? raw_target : ".");

    if (tui_is_active() || isatty(STDIN_FILENO) != 0) {
        return (bg_tasks_start_smartclean(label, sc_argc, sc_argv) == 0) ? 0 : 1;
    }
    return (smartclean_cmd_main(sc_argc, sc_argv) == 0) ? 0 : 1;
}

static int run_showcase_line(const char *cmd_str) {
    printf("  $ %s\n", cmd_str);
    fflush(stdout);
    haven_pipeline_t pl;
    char err[256];
    if (parser_parse(cmd_str, 0, &pl, err, sizeof(err)) != 0) {
        fprintf(stderr, "haven: %s\n", err);
        return 1;
    }
    int rc = 0;
    if (pl.cmd_count > 0) {
        rc = executor_run(&pl, 0, false);
    }
    parser_free_pipeline(&pl);
    fflush(stdout);
    return rc;
}

static int run_redir_demo(void) {
    const char *path = "/tmp/haven_redir_demo.txt";
    printf("[demo redir] I/O Redirection (> truncate, >> append, < stdin):\n");
    (void)run_showcase_line("echo \"line 1: written via > redirect\" > /tmp/haven_redir_demo.txt");
    (void)run_showcase_line("echo \"line 2: appended via >> redirect\" >> /tmp/haven_redir_demo.txt");
    (void)run_showcase_line("wc -l < /tmp/haven_redir_demo.txt");
    (void)run_showcase_line("cat < /tmp/haven_redir_demo.txt");
    unlink(path);
    return 0;
}

static int run_shell_demo(void) {
    printf("=== Shell Engine Showcase (Parser, Pipes, Redirection, Job Control) ===\n");
    printf("[1/3] Multi-stage POSIX pipeline (fork + pipe + dup2 + execvp):\n");
    (void)run_showcase_line(
        "printf \"scheduler\\nquarantine\\nsmartclean\\npipeline\\n\" | sort | tr a-z A-Z");

    printf("[2/3] File descriptor redirection (>, >>, <):\n");
    (void)run_redir_demo();

    printf("[3/3] Background process groups (&, jobs, SIGSTOP, bg, SIGTERM):\n");
    (void)run_showcase_line("sleep 15 &");
    (void)run_showcase_line("jobs");
    (void)run_showcase_line("kill -STOP %1");
    struct pollfd pfd = {.fd = -1, .events = 0, .revents = 0};
    (void)poll(&pfd, 0, 40);
    jobs_drain_sigchld();
    (void)run_showcase_line("jobs");
    (void)run_showcase_line("bg %1");
    (void)run_showcase_line("kill %1");
    (void)poll(&pfd, 0, 40);
    jobs_drain_sigchld();
    if (!tui_is_active()) {
        (void)jobs_notify_and_reap();
    }
    printf("[demo shell] Completed pipes, redirection, and background job-control demo.\n");
    return 0;
}

static int run_undo_demo(void) {
    char dir_tpl[] = "/tmp/haven_undo_demo_XXXXXX";
    char *dir = mkdtemp(dir_tpl);
    if (dir == NULL) {
        perror("mkdtemp");
        return 1;
    }
    char p1[128], p2[128], cmd[384];
    snprintf(p1, sizeof(p1), "%s/notes.txt", dir);
    snprintf(p2, sizeof(p2), "%s/notes_renamed.txt", dir);

    FILE *fp = fopen(p1, "w");
    if (fp != NULL) {
        fputs("Haven reversible filesystem payload\n", fp);
        fclose(fp);
    }

    printf("=== Undo & Quarantine Showcase (Intercepted mv/rm, Atomic Restore, Redo) ===\n");
    snprintf(cmd, sizeof(cmd), "mv %s %s", p1, p2);
    (void)run_showcase_line(cmd);
    (void)run_showcase_line("restore");

    snprintf(cmd, sizeof(cmd), "rm %s", p1);
    (void)run_showcase_line(cmd);
    (void)run_showcase_line("trash");
    (void)run_showcase_line("restore");

    printf("[demo undo] File restored intact: %s (%s)\n", p1,
           (access(p1, F_OK) == 0) ? "VERIFIED" : "MISSING");
    unlink(p1);
    unlink(p2);
    rmdir(dir);
    return 0;
}

static bool is_dash_port_open(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return false;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(8080);
    (void)inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    bool ok = (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    close(s);
    return ok;
}

static int cmd_dash(void) {
    if (is_dash_port_open()) {
        printf("[dash] Web Dashboard is LIVE at http://127.0.0.1:8080 (IPC: /tmp/haven.sock)\n");
        return 0;
    }

    char script_path[4096] = "dash/server.py";
    if (access(script_path, R_OK) != 0) {
        char exe_buf[4096] = {0};
        ssize_t n = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
        if (n > 0) {
            exe_buf[n] = '\0';
            char *sl = strrchr(exe_buf, '/');
            if (sl != NULL) {
                *sl = '\0';
                snprintf(script_path, sizeof(script_path), "%.*s/../dash/server.py",
                         (int)(sizeof(script_path) - 32), exe_buf);
            }
        }
    }
    if (access(script_path, R_OK) != 0) {
        fprintf(stderr, "dash: could not locate dash/server.py\n");
        return 1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        (void)setsid();
        int null_fd = open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
            (void)dup2(null_fd, STDIN_FILENO);
            (void)dup2(null_fd, STDOUT_FILENO);
            (void)dup2(null_fd, STDERR_FILENO);
            if (null_fd > 2) {
                close(null_fd);
            }
        }
        execlp("python3", "python3", script_path, "--host", "127.0.0.1", "--port", "8080",
               (char *)NULL);
        _exit(127);
    }

    struct pollfd pfd = {.fd = -1, .events = 0, .revents = 0};
    for (int i = 0; i < 10; i++) {
        (void)poll(&pfd, 0, 50);
        if (is_dash_port_open()) {
            break;
        }
    }
    if (is_dash_port_open()) {
        printf("[dash] Started Web Dashboard at http://127.0.0.1:8080 (open in browser)\n");
        return 0;
    }
    fprintf(stderr, "dash: failed to bind http://127.0.0.1:8080\n");
    return 1;
}

static long parse_clamped_long(const char *arg, long fallback, long min_v, long max_v) {
    if (arg == NULL || arg[0] == '\0') {
        return fallback;
    }
    char *endp = NULL;
    long v = strtol(arg, &endp, 10);
    if (*endp != '\0' || v <= 0) {
        return fallback;
    }
    if (v < min_v) {
        return min_v;
    }
    if (v > max_v) {
        return max_v;
    }
    return v;
}

static int cmd_demo(int argc, char **argv) {
    const char *mode = (argc >= 2) ? argv[1] : "all";
    char exe_dir[4096] = {0};
    ssize_t elen = readlink("/proc/self/exe", exe_dir, sizeof(exe_dir) - 1);
    if (elen > 0) {
        exe_dir[elen] = '\0';
        char *sl = strrchr(exe_dir, '/');
        if (sl != NULL) {
            *sl = '\0';
        }
    } else {
        snprintf(exe_dir, sizeof(exe_dir), "./build");
    }

    char cpu_bin[4096], io_bin[4096];
    snprintf(cpu_bin, sizeof(cpu_bin), "%.*s/cpu_burn", (int)(sizeof(cpu_bin) - 16), exe_dir);
    snprintf(io_bin, sizeof(io_bin), "%.*s/io_burn", (int)(sizeof(io_bin) - 16), exe_dir);
    bool have_cpu = (access(cpu_bin, X_OK) == 0);
    bool have_io = (access(io_bin, X_OK) == 0);

    if (strcmp(mode, "cpu") == 0) {
        long dur_ms = parse_clamped_long((argc >= 3) ? argv[2] : NULL, 30000L, 500L, 600000L);
        char dur_buf[32];
        snprintf(dur_buf, sizeof(dur_buf), "%ld", dur_ms);
        if (have_cpu) {
            char *rargv[] = {"run", "-p", "4", cpu_bin, dur_buf, NULL};
            return (sched_cmd_run(5, rargv) == 0) ? 0 : 1;
        }
        char sleep_buf[32];
        long sec = (dur_ms + 999L) / 1000L;
        snprintf(sleep_buf, sizeof(sleep_buf), "%ld", sec);
        char *rargv[] = {"run", "-p", "4", "sleep", sleep_buf, NULL};
        return (sched_cmd_run(5, rargv) == 0) ? 0 : 1;
    }
    if (strcmp(mode, "io") == 0) {
        long rounds = parse_clamped_long((argc >= 3) ? argv[2] : NULL, 180L, 5L, 4000L);
        char rnd_buf[32];
        snprintf(rnd_buf, sizeof(rnd_buf), "%ld", rounds);
        if (have_io) {
            char *rargv[] = {"run", "-p", "1", io_bin, rnd_buf, "45", "110", NULL};
            return (sched_cmd_run(7, rargv) == 0) ? 0 : 1;
        }
        char *rargv[] = {"run", "-p", "1", "sleep", "25", NULL};
        return (sched_cmd_run(5, rargv) == 0) ? 0 : 1;
    }

    if (strcmp(mode, "shell") == 0) {
        return run_shell_demo();
    }
    if (strcmp(mode, "redir") == 0) {
        return run_redir_demo();
    }
    if (strcmp(mode, "undo") == 0) {
        return run_undo_demo();
    }
    if (strcmp(mode, "dash") == 0) {
        return cmd_dash();
    }

    int rc = 0;
    bool do_sched = (strcmp(mode, "sched") == 0 || strcmp(mode, "all") == 0);
    bool do_clean = (strcmp(mode, "clean") == 0 || strcmp(mode, "all") == 0);
    if (!do_sched && !do_clean) {
        fprintf(stderr,
                "Usage: demo [all | shell | redir | sched | clean | undo | dash | cpu [ms] | io "
                "[rounds]] [ms]\n");
        return 1;
    }

    if (do_sched) {
        long dur_ms = parse_clamped_long((argc >= 3) ? argv[2] : NULL, 30000L, 1000L, 600000L);
        long short_ms = dur_ms / 5L;
        if (short_ms < 1000L) {
            short_ms = 1000L;
        }
        long long_ms = dur_ms + dur_ms / 3L;
        long io1_rounds = dur_ms / 160L;
        long io2_rounds = dur_ms / 150L;
        if (io1_rounds < 10L) {
            io1_rounds = 10L;
        }
        if (io2_rounds < 10L) {
            io2_rounds = 10L;
        }

        char short_buf[32], med_buf[32], long_buf[32], io1_buf[32], io2_buf[32];
        snprintf(short_buf, sizeof(short_buf), "%ld", short_ms);
        snprintf(med_buf, sizeof(med_buf), "%ld", dur_ms);
        snprintf(long_buf, sizeof(long_buf), "%ld", long_ms);
        snprintf(io1_buf, sizeof(io1_buf), "%ld", io1_rounds);
        snprintf(io2_buf, sizeof(io2_buf), "%ld", io2_rounds);

        char *mlfq_cmd[] = {"sched", "set", "mlfq", "80", NULL};
        (void)sched_cmd_control(4, mlfq_cmd);
        if (have_cpu && have_io) {
            char *j1[] = {"run", "-p", "2", cpu_bin, short_buf, NULL};
            char *j2[] = {"run", "-p", "5", cpu_bin, med_buf, NULL};
            char *j3[] = {"run", "-p", "8", cpu_bin, long_buf, NULL};
            char *j4[] = {"run", "-p", "1", io_bin, io1_buf, "45", "110", NULL};
            char *j5[] = {"run", "-p", "3", io_bin, io2_buf, "60", "90", NULL};
            (void)sched_cmd_run(5, j1);
            (void)sched_cmd_run(5, j2);
            (void)sched_cmd_run(5, j3);
            (void)sched_cmd_run(7, j4);
            (void)sched_cmd_run(7, j5);
        } else {
            char *j1[] = {"run", "-p", "4", "sleep", "20", NULL};
            char *j2[] = {"run", "-p", "2", "sleep", "25", NULL};
            (void)sched_cmd_run(5, j1);
            (void)sched_cmd_run(5, j2);
        }
        printf("[demo] Running 5 processes (%lds-%lds). Try: queue | rr | prio | mlfq | "
               "pause <pid> | resume <pid> | setprio <pid> <0-99> | kill <pid>\n",
               short_ms / 1000L, long_ms / 1000L);
    }
    if (do_clean) {
        if (bg_tasks_start_clean_demo() != 0) {
            rc = 1;
        }
    }
    return rc;
}

static int cmd_plain_menu(void) {
    static const struct {
        const char *label;
        const char *cmd;
    } items[] = {
        {"[Demo] Full System Showcase (Scheduler + SmartClean)", "demo all"},
        {"[Shell] Shell Engine Showcase (Pipes |, Redir >, Jobs &)", "demo shell"},
        {"[Shell] Multi-Stage Pipeline (printf | sort | tr)",
         "printf \"os\\nkernel\\nshell\\npipe\\n\" | sort | tr a-z A-Z"},
        {"[Shell] Spawn Background Shell Job (sleep 20 &)", "sleep 20 &"},
        {"[Shell] List Shell Background Jobs (jobs)", "jobs"},
        {"[Shell] Show Command History (history)", "history"},
        {"[Sched] Scheduler Demo (5 Long CPU + I/O Jobs, 6-40s)", "demo sched"},
        {"[Sched] Switch -> Round Robin (100 ms)", "rr 100"},
        {"[Sched] Switch -> Priority (Preemptive + Aging)", "prio"},
        {"[Sched] Switch -> MLFQ (4-Level Base 60 ms)", "mlfq 60"},
        {"[Sched] Show Ready Queue & Process Table (queue)", "queue"},
        {"[Sched] Show Turnaround / Wait / Response Stats (stats)", "stats"},
        {"[Proc]  Pause Running Process (pause)", "pause"},
        {"[Proc]  Resume Paused Process (resume)", "resume"},
        {"[Proc]  Boost Lowest-Priority Process to Prio 1", "setprio lowest 1"},
        {"[Proc]  Terminate All Scheduled Processes", "sched kill all"},
        {"[Clean] Scan Current Folder (dry-run)", "scan ."},
        {"[Clean] Scan Downloads (dry-run)", "scan downloads"},
        {"[Clean] Clean SAFE Files in Current Folder", "clean ."},
        {"[Clean] SmartClean + Quarantine Sandbox Demo", "demo clean"},
        {"[Undo]  Reversible rm/mv -> undo Showcase", "demo undo"},
        {"[Undo]  List Quarantined Files (trash)", "trash"},
        {"[Undo]  Restore Latest Batch (restore)", "restore"},
        {"[Undo]  Purge Quarantine Permanently (purge)", "purge"},
        {"[UI]    Start / Check Web Dashboard (:8080)", "dash"},
        {"[UI]    Enable ncurses TUI Mode (tui on)", "tui on"},
    };
    const size_t total = sizeof(items) / sizeof(items[0]);

    printf("\n=== Haven Kernel — Complete Feature Menu ===\n");
    for (size_t i = 0; i < total; i++) {
        printf("  %2zu) %s\n", i + 1, items[i].label);
    }
    printf("   0) Cancel\nSelect [0-%zu]: ", total);
    fflush(stdout);

    char line[64];
    if (fgets(line, sizeof(line), stdin) == NULL) {
        return 0;
    }
    long pick = strtol(line, NULL, 10);
    if (pick <= 0 || (size_t)pick > total) {
        return 0;
    }
    return run_showcase_line(items[pick - 1].cmd);
}

bool builtins_is_builtin(const char *cmd_name) {
    if (cmd_name == NULL) {
        return false;
    }
    static const char *const names[] = {
        "cd",    "exit",    "jobs",  "fg",         "bg",       "kill", "history", "help",
        "tui",   "run",     "sched", "smartclean", "rm",       "mv",   "undo",    "redo",
        "scan",    "clean", "rr",      "prio", "priority", "mlfq", "stats",
        "queue",   "pause", "resume",  "setprio", "trash", "restore", "purge",
        "menu",    "setup", "demo",    "dash",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(cmd_name, names[i]) == 0) {
            return true;
        }
    }
    return false;
}

int builtins_run(int argc, char **argv, int last_status) {
    if (argc <= 0 || argv == NULL || argv[0] == NULL) {
        return 0;
    }
    const char *name = argv[0];

    if (strcmp(name, "cd") == 0) {
        return cmd_cd(argc, argv);
    }
    if (strcmp(name, "exit") == 0) {
        return cmd_exit(argc, argv, last_status);
    }
    if (strcmp(name, "jobs") == 0) {
        jobs_print_all();
        return 0;
    }
    if (strcmp(name, "fg") == 0) {
        return jobs_bring_foreground((argc >= 2) ? argv[1] : NULL);
    }
    if (strcmp(name, "bg") == 0) {
        return jobs_continue_background((argc >= 2) ? argv[1] : NULL);
    }
    if (strcmp(name, "kill") == 0) {
        return cmd_kill(argc, argv);
    }
    if (strcmp(name, "history") == 0) {
        return cmd_history();
    }
    if (strcmp(name, "help") == 0) {
        return cmd_help();
    }
    if (strcmp(name, "tui") == 0) {
        if (argc < 2 || strcmp(argv[1], "toggle") == 0) {
            tui_set_enabled(!tui_is_active());
        } else if (strcmp(argv[1], "on") == 0) {
            tui_set_enabled(true);
        } else if (strcmp(argv[1], "off") == 0) {
            tui_set_enabled(false);
        } else {
            fprintf(stderr, "Usage: tui [on | off | toggle]\n");
            return 1;
        }
        return 0;
    }
    if (strcmp(name, "run") == 0) {
        return (sched_cmd_run(argc, argv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "sched") == 0) {
        return (sched_cmd_control(argc, argv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "smartclean") == 0) {
        jobs_restore_shell_tty();
        int rc = (smartclean_cmd_main(argc, argv) == 0) ? 0 : 1;
        jobs_restore_shell_tty();
        return rc;
    }
    if (strcmp(name, "rm") == 0) {
        return (builtin_rm(argc, argv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "mv") == 0) {
        return (builtin_mv(argc, argv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "undo") == 0) {
        return (builtin_undo(argc, argv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "redo") == 0) {
        return (builtin_redo(argc, argv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "scan") == 0) {
        return cmd_simple_clean(argc, argv, false);
    }
    if (strcmp(name, "clean") == 0) {
        return cmd_simple_clean(argc, argv, true);
    }
    if (strcmp(name, "rr") == 0) {
        char *sargv[5] = {"sched", "set", "rr", (argc >= 2) ? argv[1] : NULL, NULL};
        int sargc = (argc >= 2) ? 4 : 3;
        return (sched_cmd_control(sargc, sargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "prio") == 0 || strcmp(name, "priority") == 0) {
        char *sargv[6] = {
            "sched", "set", "priority", (argc >= 2) ? argv[1] : NULL, (argc >= 3) ? argv[2] : NULL,
            NULL};
        int sargc = 3 + ((argc >= 2) ? 1 : 0) + ((argc >= 3) ? 1 : 0);
        return (sched_cmd_control(sargc, sargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "mlfq") == 0) {
        char *sargv[5] = {"sched", "set", "mlfq", (argc >= 2) ? argv[1] : NULL, NULL};
        int sargc = (argc >= 2) ? 4 : 3;
        return (sched_cmd_control(sargc, sargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "stats") == 0) {
        char *sargv[3] = {"sched", "stats", NULL};
        return (sched_cmd_control(2, sargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "queue") == 0) {
        char *sargv[3] = {"sched", "show", NULL};
        return (sched_cmd_control(2, sargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "pause") == 0) {
        char *sargv[4] = {"sched", "pause", (argc >= 2) ? argv[1] : NULL, NULL};
        int sargc = (argc >= 2) ? 3 : 2;
        return (sched_cmd_control(sargc, sargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "resume") == 0) {
        char *sargv[4] = {"sched", "resume", (argc >= 2) ? argv[1] : NULL, NULL};
        int sargc = (argc >= 2) ? 3 : 2;
        return (sched_cmd_control(sargc, sargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "setprio") == 0) {
        char *sargv[5] = {"sched", "prio", (argc >= 2) ? argv[1] : NULL,
                          (argc >= 3) ? argv[2] : NULL, NULL};
        int sargc = 2 + ((argc >= 2) ? 1 : 0) + ((argc >= 3) ? 1 : 0);
        return (sched_cmd_control(sargc, sargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "trash") == 0) {
        char *uargv[3] = {"undo", "--list", NULL};
        return (builtin_undo(2, uargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "restore") == 0) {
        char *uargv[3] = {"undo", (argc >= 2) ? argv[1] : NULL, NULL};
        int uargc = (argc >= 2) ? 2 : 1;
        return (builtin_undo(uargc, uargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "purge") == 0) {
        char *uargv[4] = {"undo", "--purge", (argc >= 2) ? argv[1] : "--all", NULL};
        return (builtin_undo(3, uargv) == 0) ? 0 : 1;
    }
    if (strcmp(name, "menu") == 0 || strcmp(name, "setup") == 0) {
        if (tui_is_active()) {
            tui_open_menu();
            return 0;
        }
        return cmd_plain_menu();
    }
    if (strcmp(name, "demo") == 0) {
        return cmd_demo(argc, argv);
    }
    if (strcmp(name, "dash") == 0) {
        return cmd_dash();
    }
    return 127;
}

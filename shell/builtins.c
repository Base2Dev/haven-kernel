#include "shell/builtins.h"
#include "shell/jobs.h"
#include "clean/clean.h"
#include "sched/sched.h"
#include "tui/tui.h"
#include "undo/undo.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    printf("Haven Kernel Shell — Built-in Commands\n"
           "  Shell & Job Control:\n"
           "    cd [dir]                   Change working directory\n"
           "    jobs                       List active and stopped shell jobs\n"
           "    fg [%%id]                   Move job to foreground\n"
           "    bg [%%id]                   Continue stopped job in background\n"
           "    kill [-SIG] <pid|%%id>     Send signal to process or job\n"
           "    history                    Show command history\n"
           "    tui [on|off|toggle]        Toggle ncurses TUI vs plain mode\n"
           "    help                       Show this help message\n"
           "    exit [code]                Exit Haven Kernel\n"
           "  Scheduler (Dev B):\n"
           "    run [-p <0-99>] <cmd...>   Launch job under Haven CPU scheduler\n"
           "    sched set rr [ms]          Switch scheduler to Round Robin\n"
           "    sched set priority [...]   Switch scheduler to Priority\n"
           "    sched set mlfq [ms]        Switch scheduler to MLFQ\n"
           "    sched show | stats         Inspect scheduler queue and metrics\n"
           "  Safety & Storage:\n"
           "    rm / mv                    Reversible delete/move via quarantine\n"
           "    undo [--list | <id> | --purge [days]]\n"
           "                               Restore or purge quarantined items\n"
           "    smartclean [flags] [dir]   Analyze and safely clean storage\n");
    return 0;
}

bool builtins_is_builtin(const char *cmd_name) {
    if (cmd_name == NULL) {
        return false;
    }
    static const char *const names[] = {
        "cd",  "exit", "jobs",  "fg",         "bg", "kill", "history", "help",
        "tui", "run",  "sched", "smartclean", "rm", "mv",   "undo",    "redo",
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
    return 127;
}

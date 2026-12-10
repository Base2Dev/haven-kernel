#include "tui/tui.h"
#include "tui/tui_state.h"
#include "shell/builtins.h"
#include "shell/event_bus.h"
#include "shell/jobs.h"

#include <ctype.h>
#include <inttypes.h>
#include <ncurses.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

/*
 * tui/tui.c — ncurses Renderer, Line Editor & Output Capture
 */

#define TUI_INPUT_MAX 1024

#define CP_BORDER 1
#define CP_RUN 2
#define CP_READY 3
#define CP_STOP 4
#define CP_DONE 5
#define CP_ACCENT 6
#define CP_WARN 7

typedef enum {
    MENU_NONE = 0,
    MENU_MAIN = 1,
    MENU_SCHED = 2,
    MENU_RECOVERY = 3,
    MENU_DEMO = 4,
    MENU_SHELL = 5,
    MENU_SCAN = 6,
    MENU_CLEAN = 7,
    MENU_PROC = 8,
    MENU_UI = 9,
} tui_menu_page_t;

typedef struct {
    const char *label;
    const char *cmd;        /* Non-NULL: execute this command */
    tui_menu_page_t target; /* If cmd == NULL: switch to this menu page */
} tui_menu_item_t;

typedef struct {
    bool initialized;
    bool ncurses_inited;
    bool active;
    bool suspended;
    bool has_colors;
    tui_state_t state;

    /* Non-blocking line editor state */
    char input[TUI_INPUT_MAX];
    size_t input_len;
    size_t cursor;
    int hist_idx; /* -1 when editing fresh line, else index into builtins history */

    /* Choice-based menu overlay state */
    tui_menu_page_t menu_page;
    size_t menu_sel;

    /* Output capture fds (using unlinked temp file so output never blocks on 64KB pipe limit) */
    bool capturing;
    int saved_stdout;
    int saved_stderr;
    FILE *cap_file;
} tui_ctx_t;

static tui_ctx_t g_tui = {
    .initialized = false,
    .ncurses_inited = false,
    .active = false,
    .suspended = false,
    .has_colors = false,
    .hist_idx = -1,
    .menu_page = MENU_NONE,
    .menu_sel = 0,
    .capturing = false,
    .saved_stdout = -1,
    .saved_stderr = -1,
    .cap_file = NULL,
};

static const tui_menu_item_t k_menu_main[] = {
    {"Demo & Showcases (All 6 Modules)...", NULL, MENU_DEMO},
    {"Shell Engine (Pipes, Redirection, Jobs &)...", NULL, MENU_SHELL},
    {"SmartClean: Scan Storage (Dry-Run)...", NULL, MENU_SCAN},
    {"SmartClean: Clean SAFE Junk (Quarantine)...", NULL, MENU_CLEAN},
    {"Undo & Quarantine Vault (rm, mv, restore)...", NULL, MENU_RECOVERY},
    {"Live Process Controls (Pause, Resume, Prio, Kill)...", NULL, MENU_PROC},
    {"TUI & Web Dashboard (IPC / SSE Charts)...", NULL, MENU_UI},
    {"Scheduler Policy & Metrics (RR, Priority, MLFQ)...", NULL, MENU_SCHED},
    {"Close Menu", NULL, MENU_NONE},
};

static const tui_menu_item_t k_menu_demo[] = {
    {"Full System Showcase (Scheduler + SmartClean)", "demo all", MENU_NONE},
    {"Shell Engine Showcase (Pipes |, Redir >, Jobs &)", "demo shell", MENU_NONE},
    {"Scheduler Showcase (5 CPU + I/O Jobs, 6-40s)", "demo sched", MENU_NONE},
    {"SmartClean Showcase (Duplicates + Safety Tiers)", "demo clean", MENU_NONE},
    {"Undo & Quarantine Showcase (rm/mv -> restore)", "demo undo", MENU_NONE},
    {"Spawn 1 Long CPU Job (cpu_burn 30s)", "demo cpu", MENU_NONE},
    {"Spawn 1 Long I/O Job (io_burn ~28s)", "demo io", MENU_NONE},
    {"Start / Check Web Dashboard (:8080)", "dash", MENU_NONE},
    {"Back to Main Menu", NULL, MENU_MAIN},
};

static const tui_menu_item_t k_menu_shell[] = {
    {"Run Complete Shell Engine Demo (Pipes + Redir + Jobs)", "demo shell", MENU_NONE},
    {"Multi-Stage Pipeline (printf | sort | tr a-z A-Z)",
     "printf \"os\\nkernel\\nshell\\npipe\\n\" | sort | tr a-z A-Z", MENU_NONE},
    {"I/O Redirection Demo (> write, >> append, < stdin)", "demo redir", MENU_NONE},
    {"Spawn Background Shell Job (sleep 20 &)", "sleep 20 &", MENU_NONE},
    {"List Shell Background Jobs (jobs)", "jobs", MENU_NONE},
    {"Resume Stopped Shell Job in Background (bg)", "bg", MENU_NONE},
    {"Terminate Background Job %1 (kill %1)", "kill %1", MENU_NONE},
    {"Show Command History (history)", "history", MENU_NONE},
    {"Back to Main Menu", NULL, MENU_MAIN},
};

static const tui_menu_item_t k_menu_scan[] = {
    {"Scan Current Folder (dry-run)", "scan .", MENU_NONE},
    {"Scan Current Folder Including Recent (<24h)", "scan . recent", MENU_NONE},
    {"Scan Downloads ~/Downloads (dry-run)", "scan downloads", MENU_NONE},
    {"Scan User Cache ~/.cache (dry-run)", "scan cache", MENU_NONE},
    {"Scan /tmp Directory (dry-run)", "scan tmp", MENU_NONE},
    {"Run Safe Sandbox SmartClean Demo", "demo clean", MENU_NONE},
    {"Back to Main Menu", NULL, MENU_MAIN},
};

static const tui_menu_item_t k_menu_clean[] = {
    {"Clean SAFE Files in Current Folder", "clean .", MENU_NONE},
    {"Clean SAFE Files in Downloads (~/Downloads)", "clean downloads", MENU_NONE},
    {"Clean SAFE Caches (~/.cache)", "clean cache", MENU_NONE},
    {"Clean SAFE Temp Files (/tmp)", "clean tmp", MENU_NONE},
    {"Interactive Double-Confirm Clean (smartclean --apply .)", "smartclean --apply .", MENU_NONE},
    {"Back to Main Menu", NULL, MENU_MAIN},
};

static const tui_menu_item_t k_menu_recovery[] = {
    {"Run Reversible rm/mv -> restore Showcase", "demo undo", MENU_NONE},
    {"List Quarantined Files & Batches (trash)", "trash", MENU_NONE},
    {"Undo Latest Delete / Move / Clean (restore)", "restore", MENU_NONE},
    {"Redo Last Undone Quarantine Action (redo)", "redo", MENU_NONE},
    {"Purge Quarantined Items Older Than 7 Days", "purge 7", MENU_NONE},
    {"Purge All Quarantined Items Permanently (purge)", "purge", MENU_NONE},
    {"Back to Main Menu", NULL, MENU_MAIN},
};

static const tui_menu_item_t k_menu_proc[] = {
    {"Pause Currently Running Process (pause)", "pause", MENU_NONE},
    {"Resume Paused Process (resume)", "resume", MENU_NONE},
    {"Resume All Paused Processes (resume all)", "resume all", MENU_NONE},
    {"Boost Lowest-Priority Process to Prio 1", "setprio lowest 1", MENU_NONE},
    {"Terminate Latest Scheduled Process", "sched kill latest", MENU_NONE},
    {"Terminate All Scheduled Processes", "sched kill all", MENU_NONE},
    {"Spawn 1 Extra CPU Process (30s)", "demo cpu", MENU_NONE},
    {"Spawn 1 Extra I/O Process (~28s)", "demo io", MENU_NONE},
    {"Back to Main Menu", NULL, MENU_MAIN},
};

static const tui_menu_item_t k_menu_ui[] = {
    {"Start / Check Web Dashboard (http://127.0.0.1:8080)", "dash", MENU_NONE},
    {"Stream Full Telemetry to Web Dashboard (demo all)", "demo all", MENU_NONE},
    {"Show Quick Command Reference (help / F1)", "help", MENU_NONE},
    {"Switch to Plain POSIX Prompt (tui off / F2)", "tui off", MENU_NONE},
    {"Back to Main Menu", NULL, MENU_MAIN},
};

static const tui_menu_item_t k_menu_sched[] = {
    {"Round Robin (100 ms quantum)", "rr 100", MENU_NONE},
    {"Round Robin (60 ms - fast slicing)", "rr 60", MENU_NONE},
    {"Priority (Preemptive + Starvation Aging)", "prio", MENU_NONE},
    {"Priority (Non-Preemptive)", "prio --non-preemptive", MENU_NONE},
    {"Priority (Preemptive, No Aging)", "prio --no-aging", MENU_NONE},
    {"MLFQ (4-Level Base 60 ms + Boost)", "mlfq 60", MENU_NONE},
    {"MLFQ (4-Level Base 80 ms + Boost)", "mlfq 80", MENU_NONE},
    {"Show Scheduler Ready Queue & Table (queue)", "queue", MENU_NONE},
    {"View Turnaround / Wait / Response Stats (stats)", "stats", MENU_NONE},
    {"Back to Main Menu", NULL, MENU_MAIN},
};

static const tui_menu_item_t *get_menu_items(tui_menu_page_t page, size_t *count_out,
                                             const char **title_out) {
    switch (page) {
    case MENU_MAIN:
        *count_out = sizeof(k_menu_main) / sizeof(k_menu_main[0]);
        *title_out = " Haven Setup & Actions (All Modules) ";
        return k_menu_main;
    case MENU_SCHED:
        *count_out = sizeof(k_menu_sched) / sizeof(k_menu_sched[0]);
        *title_out = " Choose Scheduler Policy & Metrics ";
        return k_menu_sched;
    case MENU_RECOVERY:
        *count_out = sizeof(k_menu_recovery) / sizeof(k_menu_recovery[0]);
        *title_out = " Undo & Quarantine Vault ";
        return k_menu_recovery;
    case MENU_DEMO:
        *count_out = sizeof(k_menu_demo) / sizeof(k_menu_demo[0]);
        *title_out = " Showcase & Dummy Processes ";
        return k_menu_demo;
    case MENU_SHELL:
        *count_out = sizeof(k_menu_shell) / sizeof(k_menu_shell[0]);
        *title_out = " Shell Engine (Pipes, Redir, Jobs) ";
        return k_menu_shell;
    case MENU_SCAN:
        *count_out = sizeof(k_menu_scan) / sizeof(k_menu_scan[0]);
        *title_out = " SmartClean: Dry-Run Scan ";
        return k_menu_scan;
    case MENU_CLEAN:
        *count_out = sizeof(k_menu_clean) / sizeof(k_menu_clean[0]);
        *title_out = " SmartClean: Quarantine SAFE Junk ";
        return k_menu_clean;
    case MENU_PROC:
        *count_out = sizeof(k_menu_proc) / sizeof(k_menu_proc[0]);
        *title_out = " Live Scheduled Process Controls ";
        return k_menu_proc;
    case MENU_UI:
        *count_out = sizeof(k_menu_ui) / sizeof(k_menu_ui[0]);
        *title_out = " TUI & Web Dashboard (IPC / SSE) ";
        return k_menu_ui;
    default:
        *count_out = 0;
        *title_out = "";
        return NULL;
    }
}

static void on_event_sink(const char *json_line, void *userdata) {
    (void)userdata;
    tui_state_apply_event(&g_tui.state, json_line);
}

static void start_ncurses(void) {
    if (!g_tui.ncurses_inited) {
        if (initscr() == NULL) {
            g_tui.active = false;
            return;
        }
        cbreak();
        noecho();
        keypad(stdscr, TRUE);
        nodelay(stdscr, TRUE);
        set_escdelay(50);
        curs_set(1);

        if (has_colors()) {
            start_color();
            use_default_colors();
            init_pair(CP_BORDER, COLOR_CYAN, -1);
            init_pair(CP_RUN, COLOR_GREEN, -1);
            init_pair(CP_READY, COLOR_YELLOW, -1);
            init_pair(CP_STOP, COLOR_RED, -1);
            init_pair(CP_DONE, COLOR_WHITE, -1);
            init_pair(CP_ACCENT, COLOR_CYAN, -1);
            init_pair(CP_WARN, COLOR_MAGENTA, -1);
            g_tui.has_colors = true;
        }
        def_prog_mode();
        g_tui.ncurses_inited = true;
    } else {
        reset_prog_mode();
        cbreak();
        noecho();
        keypad(stdscr, TRUE);
        nodelay(stdscr, TRUE);
        set_escdelay(50);
        curs_set(1);
        clearok(curscr, TRUE);
    }
    g_tui.active = true;
    g_tui.suspended = false;
    g_tui.state.dirty = true;
}

static void stop_ncurses(void) {
    if (g_tui.active && !g_tui.suspended) {
        endwin();
    }
    g_tui.active = false;
    g_tui.suspended = false;
}

static void draw_hline_box(int y, int x, int w, int ch) {
    if (w <= 0) {
        return;
    }
    mvhline(y, x, ch, w);
}

static void draw_str_clipped(int y, int x, int max_w, const char *s) {
    if (max_w <= 0 || s == NULL) {
        return;
    }
    mvaddnstr(y, x, s, max_w);
}

static int color_for_state(const char *st) {
    if (strcmp(st, "RUN") == 0) {
        return CP_RUN;
    }
    if (strcmp(st, "READY") == 0) {
        return CP_READY;
    }
    if (strcmp(st, "STOP") == 0) {
        return CP_STOP;
    }
    return CP_DONE;
}

static void tui_render(void) {
    if (!g_tui.active || g_tui.suspended) {
        return;
    }

    int rows = 0, cols = 0;
    getmaxyx(stdscr, rows, cols);
    if (rows < 10 || cols < 36) {
        erase();
        draw_str_clipped(0, 0, cols, "Haven TUI: terminal too small (press F2 for plain mode)");
        refresh();
        g_tui.state.dirty = false;
        return;
    }

    erase();

    /* Count jobs by state */
    int cnt_run = 0, cnt_ready = 0, cnt_stop = 0, cnt_done = 0;
    for (size_t i = 0; i < g_tui.state.proc_count; i++) {
        const tui_proc_entry_t *p = &g_tui.state.procs[i];
        if (!p->active) {
            continue;
        }
        if (strcmp(p->state, "RUN") == 0) {
            cnt_run++;
        } else if (strcmp(p->state, "READY") == 0) {
            cnt_ready++;
        } else if (strcmp(p->state, "STOP") == 0) {
            cnt_stop++;
        } else {
            cnt_done++;
        }
    }

    /* Uppercase algo name for banner */
    char algo_upper[32];
    snprintf(algo_upper, sizeof(algo_upper), "%s", g_tui.state.algo);
    for (size_t i = 0; algo_upper[i] != '\0'; i++) {
        algo_upper[i] = (char)toupper((unsigned char)algo_upper[i]);
    }

    /* --- 1. Top Header Box (rows 0..2) --- */
    attrset(g_tui.has_colors ? COLOR_PAIR(CP_BORDER) : A_NORMAL);
    mvaddch(0, 0, '+');
    draw_hline_box(0, 1, cols - 2, '-');
    mvaddch(0, cols - 1, '+');
    draw_str_clipped(0, 2, cols - 4,
                     " haven [F1: help | F2: plain | F3: menu | Ctrl+L: redraw | PgUp/PgDn] ");
    mvaddch(1, 0, '|');
    mvaddch(1, cols - 1, '|');
    mvaddch(2, 0, '+');
    draw_hline_box(2, 1, cols - 2, '-');
    mvaddch(2, cols - 1, '+');
    attrset(A_NORMAL);

    char left_hdr[128], right_hdr[128];
    snprintf(left_hdr, sizeof(left_hdr), "Scheduler: %s (q=%ums)  SW:%llu", algo_upper,
             g_tui.state.quantum_ms, (unsigned long long)g_tui.state.switches);
    snprintf(right_hdr, sizeof(right_hdr), "Jobs: %d run  %d ready  %d stop  %d done", cnt_run,
             cnt_ready, cnt_stop, cnt_done);
    if (g_tui.has_colors) {
        attrset(COLOR_PAIR(CP_ACCENT) | A_BOLD);
    } else {
        attrset(A_BOLD);
    }
    draw_str_clipped(1, 2, cols - 4, left_hdr);
    attrset(A_NORMAL);
    int rlen = (int)strlen(right_hdr);
    if (cols - 3 - rlen > (int)strlen(left_hdr) + 3) {
        draw_str_clipped(1, cols - 2 - rlen, rlen, right_hdr);
    }

    /* Compute vertical split dimensions */
    int mid_top = 3;
    int min_bottom = 5; /* storage box (2 lines) + output/prompt (3+ lines) */
    int avail_mid = rows - mid_top - min_bottom;
    int mid_rows = (avail_mid >= 8) ? (avail_mid / 2 + 1) : (avail_mid > 3 ? avail_mid - 1 : 3);
    if (mid_rows < 3) {
        mid_rows = 3;
    }
    if (mid_top + mid_rows + 4 >= rows) {
        mid_rows = rows - mid_top - 4;
    }
    int storage_top = mid_top + mid_rows;
    /* Give Process queue extra width when terminal >= 80 cols while keeping 30s Gantt intact */
    int split_x = cols / 2;
    if (cols >= 84) {
        int want_right = 40; /* '| ' + 'P12345 ' (7) + 30 Gantt cols + '|' */
        int candidate = cols - want_right;
        if (candidate > split_x) {
            split_x = candidate;
        }
    }
    int left_w = split_x - 3;
    int right_w = cols - split_x - 3;

    /* --- 2. Middle Split: Process Queue (left) & Gantt (right) --- */
    attrset(g_tui.has_colors ? COLOR_PAIR(CP_BORDER) : A_NORMAL);
    for (int r = mid_top; r < storage_top; r++) {
        mvaddch(r, 0, '|');
        mvaddch(r, split_x, '|');
        mvaddch(r, cols - 1, '|');
    }
    mvaddch(2, split_x, '+');
    mvaddch(storage_top, 0, '+');
    draw_hline_box(storage_top, 1, cols - 2, '-');
    mvaddch(storage_top, split_x, '+');
    mvaddch(storage_top, cols - 1, '+');
    attrset(A_NORMAL);

    /* Compute average wait & turnaround across completed jobs for title summary */
    uint64_t sum_wait = 0, sum_turn = 0;
    int done_metrics_cnt = 0;
    for (size_t i = 0; i < g_tui.state.proc_count; i++) {
        const tui_proc_entry_t *p = &g_tui.state.procs[i];
        if (p->active && strcmp(p->state, "DONE") == 0 && p->turnaround_ms > 0) {
            sum_wait += p->waiting_ms;
            sum_turn += p->turnaround_ms;
            done_metrics_cnt++;
        }
    }
    char pq_title[96];
    if (done_metrics_cnt > 0 && left_w >= 44) {
        snprintf(pq_title, sizeof(pq_title), "Process queue (AvgW:%" PRIu64 "ms AvgT:%" PRIu64 "ms)",
                 sum_wait / (uint64_t)done_metrics_cnt, sum_turn / (uint64_t)done_metrics_cnt);
    } else {
        snprintf(pq_title, sizeof(pq_title), "Process queue");
    }

    attrset(A_BOLD);
    draw_str_clipped(mid_top, 2, left_w, pq_title);
    draw_str_clipped(mid_top, split_x + 2, right_w,
                     (right_w >= 34) ? "Gantt (last 30 s) [#=RUN .=WAIT]" : "Gantt (last 30 s)");
    attrset(A_NORMAL);

    if (mid_rows >= 2) {
        attrset(A_DIM);
        if (left_w >= 54) {
            draw_str_clipped(mid_top + 1, 2, left_w,
                             "PID    NAME         PRI  STATE  CPU(ms) WAIT(ms)   SW");
        } else if (left_w >= 45) {
            draw_str_clipped(mid_top + 1, 2, left_w,
                             "PID    NAME       PRI STATE  CPU(ms) WAIT(ms)  SW");
        } else if (left_w >= 37) {
            draw_str_clipped(mid_top + 1, 2, left_w, "PID    NAME       PRI STATE  CPU(ms)");
        } else {
            draw_str_clipped(mid_top + 1, 2, left_w, "PID    NAME         PRI  STATE");
        }
        attrset(A_NORMAL);
    }

    /* Order active jobs (RUN/READY/STOP) first in spawn order, then newest DONE jobs */
    size_t order[TUI_MAX_PROCS];
    size_t order_cnt = 0;
    for (size_t i = 0; i < g_tui.state.proc_count && order_cnt < TUI_MAX_PROCS; i++) {
        const tui_proc_entry_t *p = &g_tui.state.procs[i];
        if (p->active && strcmp(p->state, "DONE") != 0) {
            order[order_cnt++] = i;
        }
    }
    for (size_t rev = g_tui.state.proc_count; rev > 0 && order_cnt < TUI_MAX_PROCS; rev--) {
        size_t i = rev - 1;
        const tui_proc_entry_t *p = &g_tui.state.procs[i];
        if (p->active && strcmp(p->state, "DONE") == 0) {
            order[order_cnt++] = i;
        }
    }

    int max_list_rows = mid_rows - 2;
    for (int r = 0; r < max_list_rows && (size_t)r < order_cnt; r++) {
        const tui_proc_entry_t *p = &g_tui.state.procs[order[(size_t)r]];
        int y = mid_top + 2 + r;
        char row_left[64];
        char row_right[64] = {0};

        if (left_w >= 54) {
            snprintf(row_left, sizeof(row_left), "%-6d %-12.12s %-4d ", (int)p->pid, p->name,
                     p->prio);
            snprintf(row_right, sizeof(row_right), " %7" PRIu64 " %8" PRIu64 " %4" PRIu64, p->cpu_ms,
                     p->waiting_ms, p->switches);
        } else if (left_w >= 45) {
            snprintf(row_left, sizeof(row_left), "%-6d %-10.10s %-3d ", (int)p->pid, p->name,
                     p->prio);
            snprintf(row_right, sizeof(row_right), " %7" PRIu64 " %8" PRIu64 " %3" PRIu64, p->cpu_ms,
                     p->waiting_ms, p->switches);
        } else if (left_w >= 37) {
            snprintf(row_left, sizeof(row_left), "%-6d %-10.10s %-3d ", (int)p->pid, p->name,
                     p->prio);
            snprintf(row_right, sizeof(row_right), " %7" PRIu64, p->cpu_ms);
        } else {
            snprintf(row_left, sizeof(row_left), "%-6d %-12.12s %-4d ", (int)p->pid, p->name,
                     p->prio);
        }

        attrset(A_NORMAL);
        draw_str_clipped(y, 2, left_w, row_left);

        int st_x = 2 + (int)strlen(row_left);
        if (st_x < split_x - 1) {
            char st_buf[8];
            snprintf(st_buf, sizeof(st_buf), "%-5.5s", p->state);
            int cp = color_for_state(p->state);
            if (g_tui.has_colors) {
                attrset(COLOR_PAIR(cp) | (strcmp(p->state, "RUN") == 0 ? A_BOLD : 0));
            } else if (strcmp(p->state, "RUN") == 0) {
                attrset(A_BOLD);
            }
            draw_str_clipped(y, st_x, split_x - 1 - st_x, st_buf);
            attrset(A_NORMAL);
        }

        int mx = st_x + 5;
        if (row_right[0] != '\0' && mx < split_x - 1) {
            attrset(A_NORMAL);
            draw_str_clipped(y, mx, split_x - 1 - mx, row_right);
        }

        /* Gantt row */
        char glabel[32];
        snprintf(glabel, sizeof(glabel), "P%-5d ", (int)p->pid);
        attrset(A_NORMAL);
        draw_str_clipped(y, split_x + 2, right_w, glabel);
        int gx = split_x + 2 + (int)strlen(glabel);
        int gwidth = cols - 2 - gx;
        if (gwidth > 0) {
            int offset = (TUI_GANTT_COLS > gwidth) ? (TUI_GANTT_COLS - gwidth) : 0;
            for (int c = 0; c < gwidth && (offset + c) < TUI_GANTT_COLS; c++) {
                char gc = p->gantt[offset + c];
                if (gc == '#' && g_tui.has_colors) {
                    attrset(COLOR_PAIR(CP_RUN) | A_BOLD);
                    mvaddch(y, gx + c, '#');
                    attrset(A_NORMAL);
                } else {
                    attrset(A_NORMAL);
                    mvaddch(y, gx + c, gc);
                }
            }
        }
    }

    /* --- 3. Storage & Quarantine Bar --- */
    int storage_line = storage_top + 1;
    int storage_bot = storage_top + 2;
    attrset(g_tui.has_colors ? COLOR_PAIR(CP_BORDER) : A_NORMAL);
    mvaddch(storage_line, 0, '|');
    mvaddch(storage_line, cols - 1, '|');
    mvaddch(storage_bot, 0, '+');
    draw_hline_box(storage_bot, 1, cols - 2, '-');
    mvaddch(storage_bot, cols - 1, '+');
    attrset(A_NORMAL);

    char bar[16];
    int filled = (g_tui.state.storage_used_pct + 5) / 10;
    if (filled < 0)
        filled = 0;
    if (filled > 10)
        filled = 10;
    for (int i = 0; i < 10; i++) {
        bar[i] = (i < filled) ? '#' : '.';
    }
    bar[10] = '\0';

    char stor_left[96], stor_right[64];
    snprintf(stor_left, sizeof(stor_left), "Storage: [%s] %d%% used", bar,
             g_tui.state.storage_used_pct);
    snprintf(stor_right, sizeof(stor_right), "Quarantine: %zu item%s", g_tui.state.quarantine_items,
             (g_tui.state.quarantine_items == 1) ? "" : "s");
    draw_str_clipped(storage_line, 2, cols - 4, stor_left);
    int sr_len = (int)strlen(stor_right);
    if (cols - 3 - sr_len > (int)strlen(stor_left) + 3) {
        if (g_tui.has_colors && g_tui.state.quarantine_items > 0) {
            attron(COLOR_PAIR(CP_WARN) | A_BOLD);
        }
        draw_str_clipped(storage_line, cols - 2 - sr_len, sr_len, stor_right);
        if (g_tui.has_colors && g_tui.state.quarantine_items > 0) {
            attroff(COLOR_PAIR(CP_WARN) | A_BOLD);
        }
    }

    /* --- 4. Bottom Output Scrollback + Prompt Box --- */
    int bot_top = storage_bot + 1;
    int bot_border = rows - 1;
    int prompt_y = rows - 2;
    if (g_tui.has_colors) {
        attron(COLOR_PAIR(CP_BORDER));
    }
    for (int r = bot_top; r < bot_border; r++) {
        mvaddch(r, 0, '|');
        mvaddch(r, cols - 1, '|');
    }
    mvaddch(bot_border, 0, '+');
    draw_hline_box(bot_border, 1, cols - 2, '-');
    mvaddch(bot_border, cols - 1, '+');
    if (g_tui.has_colors) {
        attroff(COLOR_PAIR(CP_BORDER));
    }

    int out_rows = prompt_y - bot_top;
    if (out_rows > 0 && g_tui.state.out_count > 0) {
        size_t end_idx = g_tui.state.out_count;
        if (g_tui.state.out_scroll < end_idx) {
            end_idx -= g_tui.state.out_scroll;
        } else {
            end_idx = 0;
        }
        size_t first_idx = (end_idx > (size_t)out_rows) ? (end_idx - (size_t)out_rows) : 0;
        for (size_t idx = first_idx; idx < end_idx; idx++) {
            int y = bot_top + (int)(idx - first_idx);
            draw_str_clipped(y, 2, cols - 4, g_tui.state.out_lines[idx]);
        }
    }

    /* Prompt line showing current working directory */
    char prompt_prefix[128];
    builtins_format_prompt(prompt_prefix, sizeof(prompt_prefix));
    int plen = (int)strlen(prompt_prefix);
    if (g_tui.has_colors) {
        attron(COLOR_PAIR(CP_ACCENT) | A_BOLD);
    }
    draw_str_clipped(prompt_y, 2, cols - 4, prompt_prefix);
    if (g_tui.has_colors) {
        attroff(COLOR_PAIR(CP_ACCENT) | A_BOLD);
    }

    int avail_in = cols - 4 - plen;
    if (avail_in > 1) {
        size_t view_off = 0;
        if (g_tui.cursor >= (size_t)avail_in) {
            view_off = g_tui.cursor - (size_t)avail_in + 1;
        }
        draw_str_clipped(prompt_y, 2 + plen, avail_in, g_tui.input + view_off);
        int cur_x = 2 + plen + (int)(g_tui.cursor - view_off);
        if (cur_x >= cols - 1) {
            cur_x = cols - 2;
        }
        move(prompt_y, cur_x);
    }

    if (g_tui.menu_page != MENU_NONE) {
        size_t mcount = 0;
        const char *mtitle = NULL;
        const tui_menu_item_t *items = get_menu_items(g_tui.menu_page, &mcount, &mtitle);
        if (items != NULL && mcount > 0 && rows >= 8 && cols >= 38) {
            int box_w = cols - 6;
            if (box_w > 66) {
                box_w = 66;
            }
            int max_vis = rows - 6;
            if (max_vis < 3) {
                max_vis = 3;
            }
            int vis = ((int)mcount < max_vis) ? (int)mcount : max_vis;
            int box_h = vis + 4;
            int bx = (cols - box_w) / 2;
            int by = (rows - box_h) / 2;
            if (by < 1) {
                by = 1;
            }

            attrset(A_NORMAL);
            for (int r = 0; r < box_h && (by + r) < rows; r++) {
                mvhline(by + r, bx, ' ', box_w);
            }

            attrset(g_tui.has_colors ? COLOR_PAIR(CP_ACCENT) : A_BOLD);
            mvaddch(by, bx, '+');
            draw_hline_box(by, bx + 1, box_w - 2, '-');
            mvaddch(by, bx + box_w - 1, '+');
            draw_str_clipped(by, bx + 2, box_w - 4, mtitle);
            for (int r = 1; r < box_h - 1; r++) {
                mvaddch(by + r, bx, '|');
                mvaddch(by + r, bx + box_w - 1, '|');
            }
            mvaddch(by + box_h - 1, bx, '+');
            draw_hline_box(by + box_h - 1, bx + 1, box_w - 2, '-');
            mvaddch(by + box_h - 1, bx + box_w - 1, '+');
            attrset(A_NORMAL);

            size_t scroll_off = 0;
            if ((int)g_tui.menu_sel >= vis) {
                scroll_off = g_tui.menu_sel - (size_t)vis + 1;
            }
            for (int r = 0; r < vis && (scroll_off + (size_t)r) < mcount; r++) {
                size_t idx = scroll_off + (size_t)r;
                bool selected = (idx == g_tui.menu_sel);
                char row_buf[128];
                int key_num = (idx < 9) ? (int)(idx + 1) : 0;
                snprintf(row_buf, sizeof(row_buf), "%c %d) %s", selected ? '>' : ' ', key_num,
                         items[idx].label);
                attrset(selected ? (A_REVERSE | A_BOLD) : A_NORMAL);
                draw_str_clipped(by + 1 + r, bx + 2, box_w - 4, row_buf);
                attrset(A_NORMAL);
            }

            attrset(A_DIM);
            draw_str_clipped(by + box_h - 2, bx + 2, box_w - 4,
                             "Up/Down+Enter or 1-9 | 0: back | Esc: close");
            attrset(A_NORMAL);
            curs_set(0);
        }
    } else {
        curs_set(1);
    }

    refresh();
    g_tui.state.dirty = false;
}

void tui_init(bool start_enabled) {
    if (g_tui.initialized) {
        return;
    }
    tui_state_init(&g_tui.state);
    tui_state_seed_initial(&g_tui.state);
    event_bus_set_sink(on_event_sink, NULL);
    g_tui.initialized = true;

    if (start_enabled && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
        tui_state_append_output(
            &g_tui.state,
            "Haven Kernel ready. Press F3 (or type 'menu') for choices, or 'help' for commands.");
        start_ncurses();
        tui_render();
    }
}

void tui_shutdown(void) {
    if (!g_tui.initialized) {
        return;
    }
    tui_capture_end();
    stop_ncurses();
    event_bus_set_sink(NULL, NULL);
    tui_state_free(&g_tui.state);
    g_tui.initialized = false;
}

bool tui_is_active(void) {
    return g_tui.initialized && g_tui.active;
}

void tui_set_enabled(bool enabled) {
    if (!g_tui.initialized) {
        return;
    }
    if (enabled == g_tui.active) {
        return;
    }
    if (enabled) {
        if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
            fprintf(stderr, "tui: requires an interactive terminal\n");
            return;
        }
        start_ncurses();
        clearok(curscr, TRUE);
        tui_render();
    } else {
        stop_ncurses();
        jobs_restore_shell_tty();
        printf("Switched to plain mode. Type 'tui on' to return to TUI.\n");
        fflush(stdout);
    }
}

void tui_suspend(void) {
    if (!g_tui.active || g_tui.suspended) {
        return;
    }
    def_prog_mode();
    endwin();
    g_tui.suspended = true;
    jobs_restore_shell_tty();
}

void tui_resume(bool wait_for_key) {
    if (!g_tui.active || !g_tui.suspended) {
        return;
    }
    if (wait_for_key) {
        printf("\n[Press Enter to return to Haven TUI] ");
        fflush(stdout);
        int c;
        while ((c = getchar()) != '\n' && c != EOF) {
        }
    }
    reset_prog_mode();
    nodelay(stdscr, TRUE);
    keypad(stdscr, TRUE);
    curs_set(1);
    g_tui.suspended = false;
    clearok(curscr, TRUE);
    g_tui.state.dirty = true;
    tui_render();
}

void tui_on_resize(void) {
    if (!g_tui.active || g_tui.suspended) {
        return;
    }
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        if (ws.ws_row != LINES || ws.ws_col != COLS) {
            resizeterm(ws.ws_row, ws.ws_col);
        }
    }
    clearok(curscr, TRUE);
    g_tui.state.dirty = true;
    tui_render();
}

void tui_tick_and_render(void) {
    if (!g_tui.active || g_tui.suspended) {
        return;
    }
    tui_state_advance_time(&g_tui.state, time(NULL));
    if (g_tui.state.dirty) {
        tui_render();
    }
}

static void load_history_into_input(int idx) {
    if (idx < 0) {
        g_tui.input[0] = '\0';
        g_tui.input_len = 0;
        g_tui.cursor = 0;
        return;
    }
    const char *h = builtins_history_at((size_t)idx);
    if (h == NULL) {
        return;
    }
    snprintf(g_tui.input, sizeof(g_tui.input), "%.*s", (int)(sizeof(g_tui.input) - 1), h);
    g_tui.input_len = strlen(g_tui.input);
    g_tui.cursor = g_tui.input_len;
}

static int activate_menu_item(size_t idx, char *line_out, size_t line_sz) {
    size_t mcount = 0;
    const char *mtitle = NULL;
    const tui_menu_item_t *items = get_menu_items(g_tui.menu_page, &mcount, &mtitle);
    if (items == NULL || idx >= mcount) {
        return 0;
    }
    const tui_menu_item_t *it = &items[idx];
    if (it->cmd != NULL) {
        g_tui.menu_page = MENU_NONE;
        g_tui.menu_sel = 0;
        g_tui.state.dirty = true;
        snprintf(line_out, line_sz, "%.*s", (int)(line_sz - 1), it->cmd);
        tui_render();
        return 1;
    }
    g_tui.menu_page = it->target;
    g_tui.menu_sel = 0;
    g_tui.state.dirty = true;
    tui_render();
    return 0;
}

int tui_poll_input(char *line_out, size_t line_sz) {
    if (!g_tui.active || g_tui.suspended) {
        return 0;
    }

    int ch;
    while ((ch = wgetch(stdscr)) != ERR) {
        if (ch == KEY_RESIZE) {
            /* ncurses already resized stdscr before queuing KEY_RESIZE; never call resizeterm()
             * here */
            clearok(curscr, TRUE);
            g_tui.state.dirty = true;
            continue;
        }
        if (ch == 12) { /* Ctrl+L: full screen redraw */
            clearok(curscr, TRUE);
            g_tui.state.dirty = true;
            tui_render();
            continue;
        }
        if (ch == KEY_F(1)) {
            g_tui.menu_page = MENU_NONE;
            if (tui_capture_begin("help")) {
                builtins_print_help();
                tui_capture_end();
            }
            return 0;
        }
        if (ch == KEY_F(2)) {
            g_tui.menu_page = MENU_NONE;
            tui_set_enabled(false);
            return 0;
        }
        if (ch == KEY_F(3)) {
            g_tui.menu_page = (g_tui.menu_page == MENU_NONE) ? MENU_MAIN : MENU_NONE;
            g_tui.menu_sel = 0;
            g_tui.state.dirty = true;
            tui_render();
            return 0;
        }

        if (g_tui.menu_page != MENU_NONE) {
            size_t mcount = 0;
            const char *mtitle = NULL;
            (void)get_menu_items(g_tui.menu_page, &mcount, &mtitle);
            if (ch == 27 || ch == 'q' || ch == '0') {
                if (g_tui.menu_page != MENU_MAIN && ch != 27) {
                    g_tui.menu_page = MENU_MAIN;
                } else {
                    g_tui.menu_page = MENU_NONE;
                }
                g_tui.menu_sel = 0;
                g_tui.state.dirty = true;
                tui_render();
                return 0;
            }
            if (ch == KEY_UP || ch == 'k') {
                if (mcount > 0) {
                    g_tui.menu_sel = (g_tui.menu_sel == 0) ? (mcount - 1) : (g_tui.menu_sel - 1);
                    g_tui.state.dirty = true;
                }
                continue;
            }
            if (ch == KEY_DOWN || ch == 'j') {
                if (mcount > 0) {
                    g_tui.menu_sel = (g_tui.menu_sel + 1) % mcount;
                    g_tui.state.dirty = true;
                }
                continue;
            }
            if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
                if (activate_menu_item(g_tui.menu_sel, line_out, line_sz) == 1) {
                    return 1;
                }
                continue;
            }
            if (ch >= '1' && ch <= '9') {
                size_t pick = (size_t)(ch - '1');
                if (pick < mcount) {
                    if (activate_menu_item(pick, line_out, line_sz) == 1) {
                        return 1;
                    }
                }
                continue;
            }
            continue;
        }
        if (ch == 4 && g_tui.input_len == 0) { /* Ctrl+D on empty prompt */
            return -1;
        }
        if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
            snprintf(line_out, line_sz, "%.*s", (int)(line_sz - 1), g_tui.input);
            g_tui.input[0] = '\0';
            g_tui.input_len = 0;
            g_tui.cursor = 0;
            g_tui.hist_idx = -1;
            g_tui.state.dirty = true;
            tui_render();
            return 1;
        }
        if (ch == KEY_BACKSPACE || ch == 127 || ch == '\b') {
            if (g_tui.cursor > 0) {
                memmove(g_tui.input + g_tui.cursor - 1, g_tui.input + g_tui.cursor,
                        g_tui.input_len - g_tui.cursor + 1);
                g_tui.cursor--;
                g_tui.input_len--;
                g_tui.state.dirty = true;
            }
            continue;
        }
        if (ch == 21) { /* Ctrl+U */
            g_tui.input[0] = '\0';
            g_tui.input_len = 0;
            g_tui.cursor = 0;
            g_tui.state.dirty = true;
            continue;
        }
        if (ch == 12) { /* Ctrl+L */
            clearok(curscr, TRUE);
            g_tui.state.dirty = true;
            continue;
        }
        if (ch == KEY_LEFT) {
            if (g_tui.cursor > 0) {
                g_tui.cursor--;
                g_tui.state.dirty = true;
            }
            continue;
        }
        if (ch == KEY_RIGHT) {
            if (g_tui.cursor < g_tui.input_len) {
                g_tui.cursor++;
                g_tui.state.dirty = true;
            }
            continue;
        }
        if (ch == KEY_HOME || ch == 1) { /* Home / Ctrl+A */
            g_tui.cursor = 0;
            g_tui.state.dirty = true;
            continue;
        }
        if (ch == KEY_END || ch == 5) { /* End / Ctrl+E */
            g_tui.cursor = g_tui.input_len;
            g_tui.state.dirty = true;
            continue;
        }
        if (ch == KEY_UP) {
            size_t total = builtins_history_count();
            if (total > 0) {
                if (g_tui.hist_idx < 0) {
                    g_tui.hist_idx = (int)total - 1;
                } else if (g_tui.hist_idx > 0) {
                    g_tui.hist_idx--;
                }
                load_history_into_input(g_tui.hist_idx);
                g_tui.state.dirty = true;
            }
            continue;
        }
        if (ch == KEY_DOWN) {
            size_t total = builtins_history_count();
            if (g_tui.hist_idx >= 0) {
                if ((size_t)(g_tui.hist_idx + 1) < total) {
                    g_tui.hist_idx++;
                    load_history_into_input(g_tui.hist_idx);
                } else {
                    g_tui.hist_idx = -1;
                    load_history_into_input(-1);
                }
                g_tui.state.dirty = true;
            }
            continue;
        }
        if (ch == KEY_PPAGE) {
            tui_state_scroll(&g_tui.state, 3);
            continue;
        }
        if (ch == KEY_NPAGE) {
            tui_state_scroll(&g_tui.state, -3);
            continue;
        }
        if (ch >= 32 && ch <= 126 && g_tui.input_len + 1 < sizeof(g_tui.input)) {
            memmove(g_tui.input + g_tui.cursor + 1, g_tui.input + g_tui.cursor,
                    g_tui.input_len - g_tui.cursor + 1);
            g_tui.input[g_tui.cursor++] = (char)ch;
            g_tui.input_len++;
            g_tui.state.dirty = true;
        }
    }

    if (g_tui.state.dirty) {
        tui_render();
    }
    return 0;
}

bool tui_capture_begin(const char *echo_cmd) {
    if (!g_tui.active || g_tui.suspended || g_tui.capturing) {
        return false;
    }
    if (echo_cmd != NULL && echo_cmd[0] != '\0') {
        char line[TUI_INPUT_MAX + 16];
        snprintf(line, sizeof(line), "$ %.*s", TUI_INPUT_MAX, echo_cmd);
        tui_state_append_output(&g_tui.state, line);
    }

    FILE *fp = tmpfile();
    if (fp == NULL) {
        return false;
    }
    fflush(stdout);
    fflush(stderr);
    g_tui.saved_stdout = dup(STDOUT_FILENO);
    g_tui.saved_stderr = dup(STDERR_FILENO);
    if (g_tui.saved_stdout < 0 || g_tui.saved_stderr < 0) {
        if (g_tui.saved_stdout >= 0)
            close(g_tui.saved_stdout);
        if (g_tui.saved_stderr >= 0)
            close(g_tui.saved_stderr);
        g_tui.saved_stdout = -1;
        g_tui.saved_stderr = -1;
        fclose(fp);
        return false;
    }
    (void)dup2(fileno(fp), STDOUT_FILENO);
    (void)dup2(fileno(fp), STDERR_FILENO);
    g_tui.cap_file = fp;
    g_tui.capturing = true;
    return true;
}

void tui_capture_end(void) {
    if (!g_tui.capturing) {
        return;
    }
    fflush(stdout);
    fflush(stderr);
    (void)dup2(g_tui.saved_stdout, STDOUT_FILENO);
    (void)dup2(g_tui.saved_stderr, STDERR_FILENO);
    close(g_tui.saved_stdout);
    close(g_tui.saved_stderr);
    g_tui.saved_stdout = -1;
    g_tui.saved_stderr = -1;

    int fd = fileno(g_tui.cap_file);
    off_t fsize = lseek(fd, 0, SEEK_END);
    if (fsize > 0 && lseek(fd, 0, SEEK_SET) == 0) {
        size_t to_read = (fsize > 262144) ? 262144 : (size_t)fsize;
        char *buf = malloc(to_read + 1);
        if (buf != NULL) {
            size_t total = 0;
            while (total < to_read) {
                ssize_t r = read(fd, buf + total, to_read - total);
                if (r <= 0) {
                    break;
                }
                total += (size_t)r;
            }
            buf[total] = '\0';
            if (total > 0) {
                tui_state_append_output(&g_tui.state, buf);
            }
            free(buf);
        }
    }
    fclose(g_tui.cap_file);
    g_tui.cap_file = NULL;
    g_tui.capturing = false;

    /* External foreground commands restore shell_tmodes on exit; re-apply ncurses modes */
    if (g_tui.active && !g_tui.suspended) {
        reset_prog_mode();
        cbreak();
        noecho();
        keypad(stdscr, TRUE);
        nodelay(stdscr, TRUE);
        set_escdelay(50);
        curs_set(1);
    }
    tui_render();
}

void tui_log_line(const char *line) {
    if (line == NULL || line[0] == '\0') {
        return;
    }
    tui_state_append_output(&g_tui.state, line);
    if (g_tui.active && !g_tui.suspended && !g_tui.capturing) {
        tui_render();
    }
}

void tui_open_menu(void) {
    if (!g_tui.active || g_tui.suspended) {
        return;
    }
    g_tui.menu_page = MENU_MAIN;
    g_tui.menu_sel = 0;
    g_tui.state.dirty = true;
    tui_render();
}

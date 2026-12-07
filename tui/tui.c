#include "tui/tui.h"
#include "tui/tui_state.h"
#include "shell/builtins.h"
#include "shell/event_bus.h"
#include "shell/jobs.h"

#include <ctype.h>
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
    .capturing = false,
    .saved_stdout = -1,
    .saved_stderr = -1,
    .cap_file = NULL,
};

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
    if (g_tui.has_colors) {
        attron(COLOR_PAIR(CP_BORDER));
    }
    mvaddch(0, 0, '+');
    draw_hline_box(0, 1, cols - 2, '-');
    mvaddch(0, cols - 1, '+');
    draw_str_clipped(0, 2, cols - 4, " haven [F2: plain | PgUp/PgDn: scroll] ");
    mvaddch(1, 0, '|');
    mvaddch(1, cols - 1, '|');
    mvaddch(2, 0, '+');
    draw_hline_box(2, 1, cols - 2, '-');
    mvaddch(2, cols - 1, '+');
    if (g_tui.has_colors) {
        attroff(COLOR_PAIR(CP_BORDER));
    }

    char left_hdr[128], right_hdr[128];
    snprintf(left_hdr, sizeof(left_hdr), "Scheduler: %s (q=%ums)  SW:%llu", algo_upper,
             g_tui.state.quantum_ms, (unsigned long long)g_tui.state.switches);
    snprintf(right_hdr, sizeof(right_hdr), "Jobs: %d run  %d ready  %d stop  %d done", cnt_run,
             cnt_ready, cnt_stop, cnt_done);
    if (g_tui.has_colors) {
        attron(COLOR_PAIR(CP_ACCENT) | A_BOLD);
    }
    draw_str_clipped(1, 2, cols - 4, left_hdr);
    if (g_tui.has_colors) {
        attroff(COLOR_PAIR(CP_ACCENT) | A_BOLD);
    }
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
    int split_x = cols / 2;

    /* --- 2. Middle Split: Process Queue (left) & Gantt (right) --- */
    if (g_tui.has_colors) {
        attron(COLOR_PAIR(CP_BORDER));
    }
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
    if (g_tui.has_colors) {
        attroff(COLOR_PAIR(CP_BORDER));
    }

    attron(A_BOLD);
    draw_str_clipped(mid_top, 2, split_x - 3, "Process queue");
    draw_str_clipped(mid_top, split_x + 2, cols - split_x - 3, "Gantt (last 30 s)");
    attroff(A_BOLD);

    if (mid_rows >= 2) {
        attron(A_DIM);
        draw_str_clipped(mid_top + 1, 2, split_x - 3, "PID    NAME         PRI  STATE");
        attroff(A_DIM);
    }

    int max_list_rows = mid_rows - 2;
    size_t start_idx = 0;
    if (max_list_rows > 0 && g_tui.state.proc_count > (size_t)max_list_rows) {
        start_idx = g_tui.state.proc_count - (size_t)max_list_rows;
    }
    for (int r = 0; r < max_list_rows && (start_idx + (size_t)r) < g_tui.state.proc_count; r++) {
        const tui_proc_entry_t *p = &g_tui.state.procs[start_idx + (size_t)r];
        int y = mid_top + 2 + r;
        char row_left[128];
        snprintf(row_left, sizeof(row_left), "%-6d %-12.12s %-4d ", (int)p->pid, p->name, p->prio);
        draw_str_clipped(y, 2, split_x - 3, row_left);

        int st_x = 2 + (int)strlen(row_left);
        if (st_x < split_x - 1) {
            int cp = color_for_state(p->state);
            if (g_tui.has_colors) {
                attron(COLOR_PAIR(cp) | (strcmp(p->state, "RUN") == 0 ? A_BOLD : 0));
            }
            draw_str_clipped(y, st_x, split_x - 1 - st_x, p->state);
            if (g_tui.has_colors) {
                attroff(COLOR_PAIR(cp) | A_BOLD);
            }
        }

        /* Gantt row */
        char glabel[32];
        snprintf(glabel, sizeof(glabel), "P%-5d ", (int)p->pid);
        draw_str_clipped(y, split_x + 2, cols - split_x - 3, glabel);
        int gx = split_x + 2 + (int)strlen(glabel);
        int gwidth = cols - 2 - gx;
        if (gwidth > 0) {
            int offset = (TUI_GANTT_COLS > gwidth) ? (TUI_GANTT_COLS - gwidth) : 0;
            for (int c = 0; c < gwidth && (offset + c) < TUI_GANTT_COLS; c++) {
                char gc = p->gantt[offset + c];
                if (gc == '#' && g_tui.has_colors) {
                    attron(COLOR_PAIR(CP_RUN) | A_BOLD);
                    mvaddch(y, gx + c, '#');
                    attroff(COLOR_PAIR(CP_RUN) | A_BOLD);
                } else {
                    mvaddch(y, gx + c, gc);
                }
            }
        }
    }

    /* --- 3. Storage & Quarantine Bar --- */
    int storage_line = storage_top + 1;
    int storage_bot = storage_top + 2;
    if (g_tui.has_colors) {
        attron(COLOR_PAIR(CP_BORDER));
    }
    mvaddch(storage_line, 0, '|');
    mvaddch(storage_line, cols - 1, '|');
    mvaddch(storage_bot, 0, '+');
    draw_hline_box(storage_bot, 1, cols - 2, '-');
    mvaddch(storage_bot, cols - 1, '+');
    if (g_tui.has_colors) {
        attroff(COLOR_PAIR(CP_BORDER));
    }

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
        if (ch == KEY_F(2)) {
            tui_set_enabled(false);
            return 0;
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
        curs_set(1);
    }
    tui_render();
}

void tui_log_line(const char *line) {
    if (line == NULL || line[0] == '\0') {
        return;
    }
    tui_state_append_output(&g_tui.state, line);
    if (g_tui.active && !g_tui.suspended) {
        tui_render();
    }
}

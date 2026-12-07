#include "clean/clean.h"
#include "clean/clean_internal.h"
#include "events.h"
#include "undo/undo.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int cmp_report_order(const void *pa, const void *pb) {
    const clean_entry_t *a = *(const clean_entry_t *const *)pa;
    const clean_entry_t *b = *(const clean_entry_t *const *)pb;
    /* Oldest first */
    if (a->age_sec != b->age_sec) {
        return (a->age_sec > b->age_sec) ? -1 : 1;
    }
    if (a->score != b->score) {
        return (a->score > b->score) ? -1 : 1;
    }
    return strcmp(a->path, b->path);
}

static void emit_clean_file_event(const char *action, const clean_entry_t *e,
                                  const char *extra_reason) {
    char esc_path[1024];
    char esc_reason[512];
    char age_str[64];
    char payload[2048];

    haven_json_escape(esc_path, sizeof(esc_path), e->path);
    haven_json_escape(esc_reason, sizeof(esc_reason),
                      (extra_reason != NULL) ? extra_reason : e->reason);
    clean_format_duration(e->age_sec, age_str, sizeof(age_str));

    snprintf(payload, sizeof(payload),
             "\"path\":\"%s\",\"category\":\"%s\",\"bytes\":%llu,"
             "\"age\":\"%s\",\"age_band\":\"%s\",\"score\":%d,"
             "\"tier\":\"%s\",\"reason\":\"%s\"",
             esc_path, clean_category_name(e->category), (unsigned long long)e->size, age_str,
             clean_age_band_label(e->age_band), e->score, clean_tier_name(e->tier), esc_reason);
    haven_emit_event(HAVEN_EVT_CLEAN, action, payload);
}

static void emit_clean_confirm_event(const char *action, size_t count, uint64_t total_bytes,
                                     bool approved) {
    char payload[256];
    snprintf(payload, sizeof(payload), "\"count\":%zu,\"bytes\":%llu,\"approved\":%s", count,
             (unsigned long long)total_bytes, approved ? "true" : "false");
    haven_emit_event(HAVEN_EVT_CLEAN, action, payload);
}

static void print_usage(void) {
    printf("Usage: smartclean [OPTIONS] [TARGET_DIR]\n"
           "  --dry-run             Analyze and report only (default)\n"
           "  --apply               Quarantine selected candidates after double confirmation\n"
           "  --show-recent         Include files under 1 day old\n"
           "  --include-sensitive   Allow SENSITIVE files (confirmed one by one)\n"
           "  --yes                 Non-interactive approval (SAFE items only)\n"
           "  --threshold <0-100>   Minimum score for --apply (default: %d)\n"
           "  --stale-days <N>      Access-age threshold for stale files (default: %d)\n"
           "  --max-depth <N>       Maximum directory traversal depth\n"
           "  --no-refs             Skip scanning shell startup files for references\n"
           "  --summary             Print compact top-items summary + category totals\n"
           "  --help                Show this help\n",
           CLEAN_DEFAULT_THRESHOLD, CLEAN_DEFAULT_STALE_DAYS);
}

static bool parse_long_range(const char *s, long min_val, long max_val, long *out) {
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    char *endp = NULL;
    errno = 0;
    long v = strtol(s, &endp, 10);
    if (errno != 0 || *endp != '\0' || v < min_val || v > max_val) {
        return false;
    }
    *out = v;
    return true;
}

static int parse_args(int argc, char **argv, clean_opts_t *opts) {
    memset(opts, 0, sizeof(*opts));
    opts->target_dir = ".";
    opts->apply = false;
    opts->show_recent = false;
    opts->include_sensitive = false;
    opts->assume_yes = false;
    opts->scan_refs = true;
    opts->threshold = CLEAN_DEFAULT_THRESHOLD;
    opts->stale_days = CLEAN_DEFAULT_STALE_DAYS;
    opts->max_depth = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) {
            opts->apply = false;
        } else if (strcmp(argv[i], "--apply") == 0) {
            opts->apply = true;
        } else if (strcmp(argv[i], "--show-recent") == 0) {
            opts->show_recent = true;
        } else if (strcmp(argv[i], "--include-sensitive") == 0) {
            opts->include_sensitive = true;
        } else if (strcmp(argv[i], "--yes") == 0) {
            opts->assume_yes = true;
        } else if (strcmp(argv[i], "--no-refs") == 0) {
            opts->scan_refs = false;
        } else if (strcmp(argv[i], "--summary") == 0) {
            opts->summary_only = true;
        } else if (strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 1;
        } else if (strcmp(argv[i], "--threshold") == 0 && i + 1 < argc) {
            long v = 0;
            if (!parse_long_range(argv[++i], 0, 100, &v)) {
                fprintf(stderr, "smartclean: --threshold must be 0..100\n");
                return -1;
            }
            opts->threshold = (int)v;
        } else if (strcmp(argv[i], "--stale-days") == 0 && i + 1 < argc) {
            long v = 0;
            if (!parse_long_range(argv[++i], 1, 36500, &v)) {
                fprintf(stderr, "smartclean: --stale-days must be >= 1\n");
                return -1;
            }
            opts->stale_days = (int)v;
        } else if (strcmp(argv[i], "--max-depth") == 0 && i + 1 < argc) {
            long v = 0;
            if (!parse_long_range(argv[++i], 0, 1024, &v)) {
                fprintf(stderr, "smartclean: --max-depth must be >= 0\n");
                return -1;
            }
            opts->max_depth = (int)v;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "smartclean: unknown option '%s'\n", argv[i]);
            return -1;
        } else {
            opts->target_dir = argv[i];
        }
    }
    return 0;
}

static void print_report(const clean_ctx_t *ctx, clean_entry_t **sorted, size_t visible_count,
                         size_t blocked_count) {
    printf("\nSmartClean Report for %s (files scanned: %llu, dup groups: %zu, blocked: %zu)\n",
           ctx->root_real, (unsigned long long)ctx->total_files_seen, ctx->dup_groups_found,
           blocked_count);
    printf("Scoring formula: Base(Temp=65, Cache=60, Zero=55, Dup=45, Stale=30) + "
           "Age(<1d:+0, 1-6d:+10, 1-4w:+20, 1-6m:+30, >6m:+35) + Location(+5 tmp/dl/cache, -20 "
           "sensitive)\n\n");

    printf("%-10s %-40s %-10s %-10s %-10s %-5s %-10s %s\n", "CATEGORY", "FILE", "SIZE", "AGE",
           "LAST USED", "SCORE", "RISK", "WHY / IMPACT");

    size_t max_rows = ctx->opts.summary_only ? 10 : visible_count;
    clean_age_band_t last_band = CLEAN_AGE_BAND_COUNT;
    for (size_t i = 0; i < visible_count && i < max_rows; i++) {
        const clean_entry_t *e = sorted[i];
        if (e->age_band != last_band) {
            last_band = e->age_band;
            printf("--- %s ---\n", clean_age_band_label(last_band));
        }
        char sz_buf[32], age_buf[32], lu_buf[32];
        clean_format_bytes(e->size, sz_buf, sizeof(sz_buf));
        clean_format_duration(e->age_sec, age_buf, sizeof(age_buf));
        clean_format_duration(e->last_used_sec, lu_buf, sizeof(lu_buf));
        printf("%-10s %-40s %-10s %-10s %-10s %-5d %-10s %s\n", clean_category_name(e->category),
               e->path, sz_buf, age_buf, lu_buf, e->score, clean_tier_name(e->tier), e->reason);
    }
    if (visible_count > max_rows) {
        printf("  ... and %zu more item(s) omitted (--summary)\n", visible_count - max_rows);
    }

    printf("\nReclaimable Space by Category (excluding BLOCKED):\n");
    uint64_t grand_total = 0;
    for (int c = 1; c < CLEAN_CAT_COUNT; c++) {
        if (ctx->category_counts[c] > 0) {
            char sz_buf[32];
            clean_format_bytes(ctx->category_bytes[c], sz_buf, sizeof(sz_buf));
            printf("  %-10s : %4zu file(s), %s\n", clean_category_name((clean_category_t)c),
                   ctx->category_counts[c], sz_buf);
            grand_total += ctx->category_bytes[c];
        }
    }
    char total_buf[32];
    clean_format_bytes(grand_total, total_buf, sizeof(total_buf));
    printf("  Total reclaimable: %s\n", total_buf);
}

static int get_confirm_timeout_ms(void) {
    const char *env = getenv("HAVEN_CLEAN_TIMEOUT_MS");
    if (env != NULL && env[0] != '\0') {
        long val = strtol(env, NULL, 10);
        if (val >= 50 && val <= 300000) {
            return (int)val;
        }
    }
    return CLEAN_CONFIRM_TIMEOUT_MS;
}

static uint64_t clean_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool read_line_with_timeout(char *buf, size_t buf_sz, int timeout_ms) {
    if (buf == NULL || buf_sz == 0) {
        return false;
    }
    uint64_t deadline = clean_now_ms() + (uint64_t)timeout_ms;
    size_t pos = 0;

    for (;;) {
        uint64_t now = clean_now_ms();
        if (now >= deadline) {
            buf[0] = '\0';
            return false;
        }
        int rem_ms = (int)(deadline - now);

        struct pollfd pfd;
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int rc = poll(&pfd, 1, rem_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            buf[0] = '\0';
            return false;
        }
        if (rc == 0) {
            buf[0] = '\0';
            return false;
        }
        if ((pfd.revents & (POLLIN | POLLHUP)) == 0) {
            buf[0] = '\0';
            return false;
        }

        char ch = '\0';
        ssize_t r = read(STDIN_FILENO, &ch, 1);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            buf[0] = '\0';
            return false;
        }
        if (r == 0) {
            buf[pos] = '\0';
            return pos > 0;
        }
        if (ch == '\r') {
            continue;
        }
        if (ch == '\n') {
            buf[pos] = '\0';
            return true;
        }
        if (pos + 1 < buf_sz) {
            buf[pos++] = ch;
        }
    }
}

static bool toctou_recheck_safe(const clean_entry_t *e, const clean_proc_index_t *pidx,
                                char *skip_reason, size_t reason_sz) {
    struct stat st;
    if (lstat(e->path, &st) != 0) {
        snprintf(skip_reason, reason_sz, "File disappeared before cleanup (%s)", strerror(errno));
        return false;
    }
    if (!S_ISREG(st.st_mode) || st.st_dev != e->dev || st.st_ino != e->ino ||
        (uint64_t)st.st_size != e->size || st.st_mtime != e->mtime_sec) {
        snprintf(skip_reason, reason_sz, "TOCTOU check failed: file modified after scan");
        return false;
    }
    pid_t pid = 0;
    char comm[64];
    bool in_use = (pidx != NULL) ? clean_proc_index_lookup(pidx, st.st_dev, st.st_ino, e->real_path,
                                                           &pid, comm, sizeof(comm))
                                 : clean_is_file_in_use(st.st_dev, st.st_ino, e->real_path, &pid,
                                                        comm, sizeof(comm));
    if (in_use) {
        snprintf(skip_reason, reason_sz, "TOCTOU check failed: now in use by %d (%s)", (int)pid,
                 comm);
        return false;
    }
    return true;
}

static int run_apply_flow(clean_ctx_t *ctx) {
    bool interactive = isatty(STDIN_FILENO) != 0;
    if (!interactive && !ctx->opts.assume_yes) {
        fprintf(stderr, "smartclean: non-interactive --apply requires --yes (SAFE items only)\n");
        return -1;
    }

    size_t selected_count = 0;
    size_t caution_count = 0;
    uint64_t selected_bytes = 0;

    for (size_t i = 0; i < ctx->entry_count; i++) {
        clean_entry_t *e = &ctx->entries[i];
        e->selected = false;
        if (e->category == CLEAN_CAT_NONE || e->score < ctx->opts.threshold) {
            continue;
        }
        if (e->age_band == CLEAN_AGE_UNDER_1D && !ctx->opts.show_recent) {
            continue;
        }
        if (e->tier == CLEAN_TIER_BLOCKED) {
            continue;
        }
        if (e->tier == CLEAN_TIER_SENSITIVE &&
            (!interactive || !ctx->opts.include_sensitive || ctx->opts.assume_yes)) {
            continue;
        }
        if ((!interactive || ctx->opts.assume_yes) && e->tier != CLEAN_TIER_SAFE) {
            continue;
        }
        e->selected = true;
        selected_count++;
        selected_bytes += e->size;
        if (e->tier == CLEAN_TIER_CAUTION || e->tier == CLEAN_TIER_SENSITIVE) {
            caution_count++;
        }
    }

    if (selected_count == 0) {
        printf("\nNo eligible files meet threshold %d for cleanup.\n", ctx->opts.threshold);
        return 0;
    }

    if (interactive && !ctx->opts.assume_yes) {
        int timeout_ms = get_confirm_timeout_ms();
        char total_buf[32];
        clean_format_bytes(selected_bytes, total_buf, sizeof(total_buf));
        printf("\n=== Confirmation 1 of 2: Review Cleanup Plan (%zu files, %s) ===\n",
               selected_count, total_buf);

        for (size_t i = 0; i < ctx->entry_count; i++) {
            const clean_entry_t *e = &ctx->entries[i];
            if (!e->selected) {
                continue;
            }
            char sz_buf[32];
            clean_format_bytes(e->size, sz_buf, sizeof(sz_buf));
            printf("  %-9s %-9s %8s  %s%s%s\n", clean_tier_name(e->tier),
                   clean_category_name(e->category), sz_buf, e->path,
                   (e->tier == CLEAN_TIER_CAUTION || e->tier == CLEAN_TIER_SENSITIVE)
                       ? "  | Affects: "
                       : "",
                   (e->tier == CLEAN_TIER_CAUTION || e->tier == CLEAN_TIER_SENSITIVE) ? e->reason
                                                                                      : "");
        }

        char line[128];
        printf("Exclude any categories? (comma-separated: temp,cache,duplicate,stale,zero-byte, or "
               "Enter for none): ");
        fflush(stdout);
        if (!read_line_with_timeout(line, sizeof(line), timeout_ms)) {
            emit_clean_confirm_event("confirm_1", selected_count, selected_bytes, false);
            printf("\nTimed out. Cleanup cancelled.\n");
            return 0;
        }
        if (line[0] != '\0' && strcmp(line, "none") != 0) {
            bool excl[CLEAN_CAT_COUNT] = {false};
            if (strstr(line, "temp") != NULL)
                excl[CLEAN_CAT_TEMP] = true;
            if (strstr(line, "cache") != NULL)
                excl[CLEAN_CAT_CACHE] = true;
            if (strstr(line, "duplicate") != NULL)
                excl[CLEAN_CAT_DUPLICATE] = true;
            if (strstr(line, "stale") != NULL)
                excl[CLEAN_CAT_STALE] = true;
            if (strstr(line, "zero") != NULL)
                excl[CLEAN_CAT_ZERO_BYTE] = true;
            for (size_t i = 0; i < ctx->entry_count; i++) {
                clean_entry_t *e = &ctx->entries[i];
                if (e->selected && excl[e->category]) {
                    e->selected = false;
                    selected_count--;
                    selected_bytes -= e->size;
                    if (e->tier == CLEAN_TIER_CAUTION || e->tier == CLEAN_TIER_SENSITIVE) {
                        caution_count--;
                    }
                }
            }
        }

        for (size_t i = 0; i < ctx->entry_count; i++) {
            clean_entry_t *e = &ctx->entries[i];
            if (!e->selected) {
                continue;
            }
            if (e->tier == CLEAN_TIER_CAUTION || e->tier == CLEAN_TIER_SENSITIVE) {
                printf("  [%s] %s\n    Affects: %s\n    Include this file? [y/N]: ",
                       clean_tier_name(e->tier), e->path, e->reason);
                fflush(stdout);
                if (!read_line_with_timeout(line, sizeof(line), timeout_ms) ||
                    (line[0] != 'y' && line[0] != 'Y')) {
                    e->selected = false;
                    selected_count--;
                    selected_bytes -= e->size;
                    caution_count--;
                }
            }
        }

        if (selected_count == 0) {
            emit_clean_confirm_event("confirm_1", 0, 0, false);
            printf("Cleanup cancelled (no items approved).\n");
            return 0;
        }

        clean_format_bytes(selected_bytes, total_buf, sizeof(total_buf));
        printf("Approve selection of %zu file(s) (%s)? Type 'yes' to continue: ", selected_count,
               total_buf);
        fflush(stdout);
        if (!read_line_with_timeout(line, sizeof(line), timeout_ms) || strcmp(line, "yes") != 0) {
            emit_clean_confirm_event("confirm_1", selected_count, selected_bytes, false);
            printf("Cleanup cancelled at confirmation 1.\n");
            return 0;
        }
        emit_clean_confirm_event("confirm_1", selected_count, selected_bytes, true);

        /* Confirmation 2: Final typed exact count */
        printf("\n=== Confirmation 2 of 2: Final Verification ===\n");
        printf("Summary: %zu files, %s, %zu need caution\n", selected_count, total_buf,
               caution_count);
        printf("Type 'CLEAN %zu' within %d seconds to proceed (bare 'y' or Enter cancels): ",
               selected_count, timeout_ms / 1000);
        fflush(stdout);

        char expected[64];
        snprintf(expected, sizeof(expected), "CLEAN %zu", selected_count);
        if (!read_line_with_timeout(line, sizeof(line), timeout_ms)) {
            emit_clean_confirm_event("confirm_2", selected_count, selected_bytes, false);
            printf("\nTimed out after %d seconds. Cleanup cancelled.\n", timeout_ms / 1000);
            return 0;
        }
        if (strcmp(line, expected) != 0) {
            emit_clean_confirm_event("confirm_2", selected_count, selected_bytes, false);
            printf("Mismatch (expected '%s'). Cleanup cancelled.\n", expected);
            return 0;
        }
        emit_clean_confirm_event("confirm_2", selected_count, selected_bytes, true);
    } else {
        emit_clean_confirm_event("confirm_1", selected_count, selected_bytes, true);
        emit_clean_confirm_event("confirm_2", selected_count, selected_bytes, true);
    }

    char batch_id[64];
    snprintf(batch_id, sizeof(batch_id), "smartclean_%lld", (long long)ctx->now_sec);

    clean_proc_index_t *pidx = clean_proc_index_create();
    size_t moved = 0;
    size_t skipped = 0;
    for (size_t i = 0; i < ctx->entry_count; i++) {
        clean_entry_t *e = &ctx->entries[i];
        if (!e->selected) {
            continue;
        }
        char skip_reason[256];
        if (!toctou_recheck_safe(e, pidx, skip_reason, sizeof(skip_reason))) {
            printf("  [SKIPPED] %s: %s\n", e->path, skip_reason);
            emit_clean_file_event("skipped", e, skip_reason);
            skipped++;
            continue;
        }

        int qrc = haven_quarantine_path(e->path, "smartclean --apply", batch_id);
        if (qrc != 0) {
            snprintf(skip_reason, sizeof(skip_reason), "Quarantine failed (err=%d)", qrc);
            printf("  [SKIPPED] %s: %s\n", e->path, skip_reason);
            emit_clean_file_event("skipped", e, skip_reason);
            skipped++;
            continue;
        }

        emit_clean_file_event("quarantined", e, NULL);
        moved++;
    }
    clean_proc_index_free(pidx);

    printf("\nSmartClean complete: %zu quarantined (batch %s), %zu skipped.\n", moved, batch_id,
           skipped);
    return 0;
}

int smartclean_cmd_main(int argc, char **argv) {
    clean_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.now_sec = time(NULL);
    ctx.current_uid = geteuid();

    int parse_rc = parse_args(argc, argv, &ctx.opts);
    if (parse_rc > 0) {
        return 0;
    }
    if (parse_rc < 0) {
        return -1;
    }

    if (clean_scan_tree(&ctx) != 0) {
        clean_free_ctx(&ctx);
        return -1;
    }

    clean_run_impact_checks(&ctx);

    clean_entry_t **visible = malloc((ctx.entry_count + 1) * sizeof(*visible));
    if (visible == NULL) {
        clean_free_ctx(&ctx);
        return -1;
    }

    size_t vis_count = 0;
    size_t blocked_count = 0;
    memset(ctx.category_counts, 0, sizeof(ctx.category_counts));
    memset(ctx.category_bytes, 0, sizeof(ctx.category_bytes));
    for (size_t i = 0; i < ctx.entry_count; i++) {
        clean_entry_t *e = &ctx.entries[i];
        if (e->category == CLEAN_CAT_NONE) {
            continue;
        }
        if (e->age_band == CLEAN_AGE_UNDER_1D && !ctx.opts.show_recent) {
            continue;
        }
        if (e->tier == CLEAN_TIER_BLOCKED) {
            blocked_count++;
        } else {
            ctx.category_counts[e->category]++;
            ctx.category_bytes[e->category] += e->size;
        }
        visible[vis_count++] = e;
        if (!ctx.opts.summary_only || vis_count <= 20) {
            emit_clean_file_event("scan_result", e, NULL);
        }
    }

    qsort(visible, vis_count, sizeof(*visible), cmp_report_order);
    print_report(&ctx, visible, vis_count, blocked_count);
    free(visible);

    int rc = 0;
    if (ctx.opts.apply) {
        rc = run_apply_flow(&ctx);
    } else {
        printf("\nDry-run complete (no files moved). Re-run with --apply to quarantine.\n");
    }

    clean_free_ctx(&ctx);
    return rc;
}

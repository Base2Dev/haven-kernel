#include "undo/undo.h"
#include "undo/undo_internal.h"

#include <errno.h>
#include <libgen.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * undo/undo_cmds.c — Reversible rm, mv, undo, and redo Shell Builtins
 *
 * Responsibility:
 *   Intercepts destructive file commands (`rm`, `mv`) inside the Haven shell
 *   so files and directories are safely moved to ~/.haven/quarantine/ rather
 *   than permanently unlinked, and implements `undo` / `redo` with full edge-case
 *   handling (missing parents, restore collisions, cross-device moves, purge).
 */

static void build_cmd_summary(int argc, char **argv, char *out, size_t out_sz) {
    size_t pos = 0;
    out[0] = '\0';
    for (int i = 0; i < argc && pos + 2 < out_sz; i++) {
        int n = snprintf(out + pos, out_sz - pos, "%s%s", (i == 0) ? "" : " ", argv[i]);
        if (n < 0 || (size_t)n >= out_sz - pos) {
            break;
        }
        pos += (size_t)n;
    }
}

static bool is_dot_or_root(const char *path) {
    if (strcmp(path, "/") == 0 || strcmp(path, ".") == 0 || strcmp(path, "..") == 0) {
        return true;
    }
    const char *slash = strrchr(path, '/');
    if (slash != NULL) {
        const char *base = slash + 1;
        if (strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
            return true;
        }
    }
    return false;
}

int builtin_rm(int argc, char **argv) {
    bool recursive = false;
    bool force = false;
    bool verbose = false;
    int arg_i = 1;

    while (arg_i < argc && argv[arg_i][0] == '-' && argv[arg_i][1] != '\0') {
        if (strcmp(argv[arg_i], "--") == 0) {
            arg_i++;
            break;
        }
        if (strcmp(argv[arg_i], "--recursive") == 0) {
            recursive = true;
        } else if (strcmp(argv[arg_i], "--force") == 0) {
            force = true;
        } else if (strcmp(argv[arg_i], "--verbose") == 0) {
            verbose = true;
        } else {
            for (const char *p = argv[arg_i] + 1; *p != '\0'; p++) {
                if (*p == 'r' || *p == 'R') {
                    recursive = true;
                } else if (*p == 'f') {
                    force = true;
                } else if (*p == 'v') {
                    verbose = true;
                } else if (*p == 'i') {
                    /* No-op: reversible quarantine already protects against loss */
                } else {
                    fprintf(stderr, "rm: invalid option -- '%c'\n", *p);
                    return -1;
                }
            }
        }
        arg_i++;
    }

    if (arg_i >= argc) {
        if (force) {
            return 0;
        }
        fprintf(stderr, "Usage: rm [-rfv] <file...>\n");
        return -1;
    }

    char cmd_ctx[256];
    build_cmd_summary(argc, argv, cmd_ctx, sizeof(cmd_ctx));

    char batch_id[128];
    undo_next_batch_id("rm", batch_id, sizeof(batch_id));

    int overall_rc = 0;
    for (int i = arg_i; i < argc; i++) {
        const char *target = argv[i];
        if (is_dot_or_root(target)) {
            fprintf(stderr, "rm: refusing to remove '%s'\n", target);
            overall_rc = -1;
            continue;
        }

        struct stat st;
        if (lstat(target, &st) != 0) {
            if (force && errno == ENOENT) {
                continue;
            }
            fprintf(stderr, "rm: cannot remove '%s': %s\n", target, strerror(errno));
            overall_rc = -1;
            continue;
        }

        if (S_ISDIR(st.st_mode) && !recursive) {
            fprintf(stderr, "rm: cannot remove '%s': Is a directory (use -r)\n", target);
            overall_rc = -1;
            continue;
        }

        int qrc = haven_quarantine_path(target, cmd_ctx, batch_id);
        if (qrc != 0) {
            fprintf(stderr, "rm: failed to quarantine '%s': %s\n", target, strerror(-qrc));
            overall_rc = -1;
        } else if (verbose) {
            printf("quarantined '%s'\n", target);
        }
    }

    return overall_rc;
}

static const char *path_leaf(const char *path) {
    const char *slash = strrchr(path, '/');
    return (slash != NULL && slash[1] != '\0') ? (slash + 1) : path;
}

int builtin_mv(int argc, char **argv) {
    bool no_clobber = false;
    bool verbose = false;
    int arg_i = 1;

    while (arg_i < argc && argv[arg_i][0] == '-' && argv[arg_i][1] != '\0') {
        if (strcmp(argv[arg_i], "--") == 0) {
            arg_i++;
            break;
        }
        if (strcmp(argv[arg_i], "--no-clobber") == 0) {
            no_clobber = true;
        } else if (strcmp(argv[arg_i], "--verbose") == 0) {
            verbose = true;
        } else {
            for (const char *p = argv[arg_i] + 1; *p != '\0'; p++) {
                if (*p == 'f') {
                    no_clobber = false;
                } else if (*p == 'n') {
                    no_clobber = true;
                } else if (*p == 'v') {
                    verbose = true;
                } else if (*p == 'i') {
                    /* Safe overwrite via quarantine */
                } else {
                    fprintf(stderr, "mv: invalid option -- '%c'\n", *p);
                    return -1;
                }
            }
        }
        arg_i++;
    }

    int num_paths = argc - arg_i;
    if (num_paths < 2) {
        fprintf(stderr, "Usage: mv [-fnv] <source...> <dest>\n");
        return -1;
    }

    char qdir[HAVEN_MAX_PATH];
    int qrc = undo_ensure_quarantine_dir(qdir, sizeof(qdir));
    if (qrc != 0) {
        fprintf(stderr, "mv: cannot access quarantine dir: %s\n", strerror(-qrc));
        return -1;
    }

    const char *dst_raw = argv[argc - 1];
    struct stat st_dst;
    bool dst_is_dir = (stat(dst_raw, &st_dst) == 0 && S_ISDIR(st_dst.st_mode));
    if (num_paths > 2 && !dst_is_dir) {
        fprintf(stderr, "mv: target '%s' is not a directory\n", dst_raw);
        return -1;
    }

    char cmd_ctx[256];
    build_cmd_summary(argc, argv, cmd_ctx, sizeof(cmd_ctx));

    char batch_id[128];
    undo_next_batch_id("mv", batch_id, sizeof(batch_id));

    char dst_abs_base[HAVEN_MAX_PATH];
    if (undo_resolve_abs_path(dst_raw, dst_abs_base, sizeof(dst_abs_base)) != 0) {
        fprintf(stderr, "mv: cannot resolve destination '%s'\n", dst_raw);
        return -1;
    }

    int overall_rc = 0;
    for (int i = arg_i; i < argc - 1; i++) {
        char src_abs[HAVEN_MAX_PATH];
        if (undo_resolve_abs_path(argv[i], src_abs, sizeof(src_abs)) != 0) {
            fprintf(stderr, "mv: cannot resolve '%s'\n", argv[i]);
            overall_rc = -1;
            continue;
        }

        struct stat st_src;
        if (lstat(src_abs, &st_src) != 0) {
            fprintf(stderr, "mv: cannot stat '%s': %s\n", argv[i], strerror(errno));
            overall_rc = -1;
            continue;
        }

        char target_abs[HAVEN_MAX_PATH];
        if (dst_is_dir) {
            const char *leaf = path_leaf(src_abs);
            size_t dlen = strlen(dst_abs_base);
            size_t llen = strlen(leaf);
            if (dlen + 1 + llen >= sizeof(target_abs)) {
                fprintf(stderr, "mv: destination path too long\n");
                overall_rc = -1;
                continue;
            }
            memcpy(target_abs, dst_abs_base, dlen);
            target_abs[dlen] = '/';
            memcpy(target_abs + dlen + 1, leaf, llen + 1);
        } else {
            snprintf(target_abs, sizeof(target_abs), "%s", dst_abs_base);
        }

        struct stat st_target;
        if (lstat(target_abs, &st_target) == 0) {
            if (st_src.st_dev == st_target.st_dev && st_src.st_ino == st_target.st_ino) {
                fprintf(stderr, "mv: '%s' and '%s' are the same file\n", argv[i], target_abs);
                overall_rc = -1;
                continue;
            }
            if (no_clobber) {
                continue;
            }
            /* Quarantine the file about to be overwritten first so `undo` restores both */
            int over_rc = haven_quarantine_path(target_abs, cmd_ctx, batch_id);
            if (over_rc != 0) {
                fprintf(stderr, "mv: failed to quarantine overwritten target '%s': %s\n",
                        target_abs, strerror(-over_rc));
                overall_rc = -1;
                continue;
            }
        }

        uint64_t sz = undo_calc_size(src_abs);
        bool cross_fs = false;
        int mrc = undo_move_path(src_abs, target_abs, &cross_fs);
        if (mrc != 0) {
            fprintf(stderr, "mv: cannot move '%s' to '%s': %s\n", src_abs, target_abs,
                    strerror(-mrc));
            overall_rc = -1;
            continue;
        }
        if (cross_fs) {
            fprintf(stderr,
                    "haven: notice: cross-filesystem mv '%s' -> '%s' is not atomic "
                    "(copied and unlinked)\n",
                    src_abs, target_abs);
        }

        char move_qid[256];
        int lrc = undo_log_append_move(qdir, src_abs, target_abs, cmd_ctx, batch_id, st_src.st_mode,
                                       st_src.st_uid, st_src.st_gid, st_src.st_dev, sz,
                                       S_ISDIR(st_src.st_mode), S_ISLNK(st_src.st_mode), move_qid,
                                       sizeof(move_qid));
        if (lrc != 0) {
            fprintf(stderr, "mv: warning: moved '%s', but failed to log undo entry: %s\n",
                    target_abs, strerror(-lrc));
        } else {
            undo_emit_fs_event("move", target_abs, sz, move_qid);
        }

        if (verbose) {
            printf("renamed '%s' -> '%s'\n", src_abs, target_abs);
        }
    }

    return overall_rc;
}

static void format_human_bytes(uint64_t bytes, char *buf, size_t buf_sz) {
    if (bytes < 1024ULL) {
        snprintf(buf, buf_sz, "%llu B", (unsigned long long)bytes);
    } else if (bytes < 1024ULL * 1024ULL) {
        snprintf(buf, buf_sz, "%.1f KB", (double)bytes / 1024.0);
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        snprintf(buf, buf_sz, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else {
        snprintf(buf, buf_sz, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    }
}

static int print_undo_list(const undo_log_t *log) {
    if (log->count == 0) {
        printf("Quarantine log is empty.\n");
        return 0;
    }

    printf("%-24s %-8s %-9s %-10s %-20s %s\n", "ID", "TYPE", "STATE", "SIZE", "TIME",
           "ORIGINAL PATH (CMD)");
    for (size_t i = 0; i < log->count; i++) {
        const undo_record_t *r = &log->items[i];
        const char *st = "ACTIVE";
        if (r->state == UNDO_STATE_RESTORED) {
            st = "RESTORED";
        } else if (r->state == UNDO_STATE_PURGED) {
            st = "PURGED";
        }
        char sz[32];
        format_human_bytes(r->size_bytes, sz, sizeof(sz));

        char tbuf[32];
        struct tm tm_info;
        localtime_r(&r->timestamp, &tm_info);
        strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm_info);

        printf("%-24s %-8s %-9s %-10s %-20s %s (%s)\n", r->qid,
               (r->op == UNDO_OP_MOVE) ? "MOVE" : "QUAR", st, sz, tbuf, r->orig_path, r->cmd);
    }
    return 0;
}

static void make_suffix_path(const char *base_path, char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s.restored", base_path);
    struct stat st;
    if (lstat(out, &st) != 0 && errno == ENOENT) {
        return;
    }
    for (unsigned long k = 1; k < 100000UL; k++) {
        snprintf(out, out_sz, "%s.restored.%lu", base_path, k);
        if (lstat(out, &st) != 0 && errno == ENOENT) {
            return;
        }
    }
}

/*
 * Resolves destination collision and missing parent directories before restoring `src` to `dst`.
 * Updates `final_dst` with the chosen restoration path. Returns 0 to proceed, 1 to cancel, -err.
 */
static int prepare_restore_destination(const char *orig_dst, const char *qid, char *final_dst,
                                       size_t final_sz) {
    snprintf(final_dst, final_sz, "%.*s", (int)(final_sz - 1), orig_dst);

    int mrc = undo_mkdir_parents(final_dst, 0755);
    if (mrc != 0) {
        /* Fallback location when original parent cannot be recreated */
        char cwd[HAVEN_MAX_PATH];
        const char *base = path_leaf(orig_dst);
        if (getcwd(cwd, sizeof(cwd)) != NULL) {
            snprintf(final_dst, final_sz, "%s/haven_restored_%s", cwd, base);
        } else {
            const char *home = getenv("HOME");
            snprintf(final_dst, final_sz, "%s/haven_restored_%s", home ? home : "/tmp", base);
        }
        fprintf(stderr,
                "undo: warning: could not recreate parent of '%s' (%s); "
                "restoring to fallback '%s'\n",
                orig_dst, strerror(-mrc), final_dst);
    }

    struct stat st;
    if (lstat(final_dst, &st) == 0) {
        const char *nonint = getenv("HAVEN_UNDO_NONINTERACTIVE");
        bool interactive = (isatty(STDIN_FILENO) != 0) && (isatty(STDOUT_FILENO) != 0) &&
                           (nonint == NULL || strcmp(nonint, "1") != 0);
        if (interactive) {
            printf("undo: destination '%s' already exists.\n"
                   "  [s] Restore with suffix, [o] Overwrite (quarantine existing), [c] Cancel "
                   "[s]: ",
                   final_dst);
            fflush(stdout);
            char ans[32] = {0};
            if (fgets(ans, sizeof(ans), stdin) != NULL) {
                if (ans[0] == 'c' || ans[0] == 'C') {
                    printf("undo: cancelled restore of '%s'\n", orig_dst);
                    return 1;
                }
                if (ans[0] == 'o' || ans[0] == 'O') {
                    int qrc = haven_quarantine_path(final_dst, "undo overwrite", NULL);
                    if (qrc != 0) {
                        fprintf(stderr, "undo: failed to quarantine existing '%s': %s\n", final_dst,
                                strerror(-qrc));
                        return qrc;
                    }
                    return 0;
                }
            }
        }
        char suffixed[HAVEN_MAX_PATH];
        make_suffix_path(final_dst, suffixed, sizeof(suffixed));
        fprintf(stderr, "undo: notice: '%s' already exists (qid=%s); restoring to '%s'\n",
                final_dst, qid, suffixed);
        snprintf(final_dst, final_sz, "%.*s", (int)(final_sz - 1), suffixed);
    }
    return 0;
}

static int restore_single_record(const char *qdir, const undo_record_t *rec) {
    if (rec->op == UNDO_OP_MOVE) {
        struct stat st_moved;
        if (lstat(rec->dst_path, &st_moved) != 0) {
            fprintf(stderr, "undo: moved item '%s' no longer exists: %s\n", rec->dst_path,
                    strerror(errno));
            return -errno;
        }
        char dest[HAVEN_MAX_PATH];
        int prc = prepare_restore_destination(rec->orig_path, rec->qid, dest, sizeof(dest));
        if (prc > 0) {
            return 0;
        }
        if (prc < 0) {
            return prc;
        }

        bool cross_fs = false;
        int mrc = undo_move_path(rec->dst_path, dest, &cross_fs);
        if (mrc != 0) {
            fprintf(stderr, "undo: failed to move '%s' back to '%s': %s\n", rec->dst_path, dest,
                    strerror(-mrc));
            return mrc;
        }
        if (cross_fs) {
            fprintf(stderr, "haven: notice: cross-filesystem undo move is not atomic\n");
        }
        int lrc = undo_log_append_state(qdir, rec->qid, UNDO_STATE_RESTORED);
        if (lrc != 0) {
            return lrc;
        }
        undo_emit_fs_event("restore", dest, rec->size_bytes, rec->qid);
        printf("Restored move: '%s' -> '%s'\n", rec->dst_path, dest);
        return 0;
    }

    /* UNDO_OP_QUARANTINE */
    char qpath[HAVEN_MAX_PATH];
    undo_format_qpath(qdir, rec->qid, qpath, sizeof(qpath));

    struct stat st_q;
    if (lstat(qpath, &st_q) != 0) {
        fprintf(stderr, "undo: quarantined payload '%s' missing: %s\n", qpath, strerror(errno));
        return -errno;
    }

    char dest[HAVEN_MAX_PATH];
    int prc = prepare_restore_destination(rec->orig_path, rec->qid, dest, sizeof(dest));
    if (prc > 0) {
        return 0;
    }
    if (prc < 0) {
        return prc;
    }

    bool cross_fs = false;
    int mrc = undo_move_path(qpath, dest, &cross_fs);
    if (mrc != 0) {
        fprintf(stderr, "undo: failed to restore '%s' to '%s': %s\n", qpath, dest, strerror(-mrc));
        return mrc;
    }
    if (cross_fs) {
        fprintf(stderr, "haven: notice: cross-filesystem restore is not atomic\n");
    }

    int lrc = undo_log_append_state(qdir, rec->qid, UNDO_STATE_RESTORED);
    if (lrc != 0) {
        return lrc;
    }
    undo_emit_fs_event("restore", dest, rec->size_bytes, rec->qid);
    printf("Restored: '%s'\n", dest);
    return 0;
}

static int run_purge(const char *qdir, undo_log_t *log, long days) {
    time_t now = time(NULL);
    time_t cutoff = (days <= 0) ? now : (now - (time_t)days * 86400);
    size_t purged_count = 0;

    for (size_t i = 0; i < log->count; i++) {
        undo_record_t *r = &log->items[i];
        if (r->state == UNDO_STATE_PURGED) {
            continue;
        }
        if (days > 0 && r->timestamp > cutoff) {
            continue;
        }
        if (r->op == UNDO_OP_QUARANTINE && r->state == UNDO_STATE_ACTIVE) {
            char qpath[HAVEN_MAX_PATH];
            undo_format_qpath(qdir, r->qid, qpath, sizeof(qpath));
            struct stat st;
            if (lstat(qpath, &st) == 0) {
                int rrc = undo_remove_recursive(qpath);
                if (rrc != 0) {
                    fprintf(stderr, "undo: failed to purge '%s': %s\n", qpath, strerror(-rrc));
                    continue;
                }
            }
        }
        if (undo_log_append_state(qdir, r->qid, UNDO_STATE_PURGED) == 0) {
            undo_emit_fs_event("purge", r->orig_path, r->size_bytes, r->qid);
            purged_count++;
        }
    }

    printf("Purged %zu record(s) older than %ld day(s).\n", purged_count, days);
    return 0;
}

int builtin_undo(int argc, char **argv) {
    char qdir[HAVEN_MAX_PATH];
    int qrc = undo_ensure_quarantine_dir(qdir, sizeof(qdir));
    if (qrc != 0) {
        fprintf(stderr, "undo: cannot access quarantine dir: %s\n", strerror(-qrc));
        return -1;
    }

    undo_log_t log;
    int lrc = undo_log_load(qdir, &log);
    if (lrc != 0) {
        fprintf(stderr, "undo: failed to read metadata log: %s\n", strerror(-lrc));
        return -1;
    }

    int rc = 0;
    if (argc >= 2 && (strcmp(argv[1], "--list") == 0 || strcmp(argv[1], "-l") == 0)) {
        rc = print_undo_list(&log);
    } else if (argc >= 2 && strcmp(argv[1], "--purge") == 0) {
        long days = 30;
        if (argc >= 3) {
            if (strcmp(argv[2], "--all") == 0) {
                days = 0;
            } else {
                char *endp = NULL;
                days = strtol(argv[2], &endp, 10);
                if (argv[2][0] == '\0' || *endp != '\0' || days < 0) {
                    fprintf(stderr, "undo: invalid day count '%s'\n", argv[2]);
                    undo_log_free(&log);
                    return -1;
                }
            }
        }
        rc = run_purge(qdir, &log, days);
    } else if (argc >= 2 && strcmp(argv[1], "--help") == 0) {
        printf("Usage: undo [--list | <id> | --purge [days]]\n");
    } else if (argc >= 2) {
        const char *target_id = argv[1];
        size_t restored = 0;
        /* Match either specific qid or an entire batch_id in reverse order */
        for (size_t i = log.count; i > 0; i--) {
            const undo_record_t *r = &log.items[i - 1];
            if (r->state != UNDO_STATE_ACTIVE) {
                continue;
            }
            if (strcmp(r->qid, target_id) == 0 || strcmp(r->batch_id, target_id) == 0) {
                if (restore_single_record(qdir, r) != 0) {
                    rc = -1;
                } else {
                    restored++;
                }
            }
        }
        if (restored == 0 && rc == 0) {
            fprintf(stderr, "undo: no active quarantined item matching '%s'\n", target_id);
            rc = -1;
        }
    } else {
        /* Restore the most recent active operation / batch */
        const char *latest_batch = NULL;
        for (size_t i = log.count; i > 0; i--) {
            if (log.items[i - 1].state == UNDO_STATE_ACTIVE) {
                latest_batch = log.items[i - 1].batch_id;
                break;
            }
        }
        if (latest_batch == NULL) {
            printf("Nothing to undo.\n");
        } else {
            for (size_t i = log.count; i > 0; i--) {
                const undo_record_t *r = &log.items[i - 1];
                if (r->state == UNDO_STATE_ACTIVE && strcmp(r->batch_id, latest_batch) == 0) {
                    if (restore_single_record(qdir, r) != 0) {
                        rc = -1;
                    }
                }
            }
        }
    }

    undo_log_free(&log);
    return rc;
}

int builtin_redo(int argc, char **argv) {
    (void)argc;
    (void)argv;

    char qdir[HAVEN_MAX_PATH];
    int qrc = undo_ensure_quarantine_dir(qdir, sizeof(qdir));
    if (qrc != 0) {
        fprintf(stderr, "redo: cannot access quarantine dir: %s\n", strerror(-qrc));
        return -1;
    }

    undo_log_t log;
    int lrc = undo_log_load(qdir, &log);
    if (lrc != 0) {
        fprintf(stderr, "redo: failed to read metadata log: %s\n", strerror(-lrc));
        return -1;
    }

    const char *latest_batch = NULL;
    for (size_t i = log.count; i > 0; i--) {
        if (log.items[i - 1].state == UNDO_STATE_RESTORED) {
            latest_batch = log.items[i - 1].batch_id;
            break;
        }
    }

    if (latest_batch == NULL) {
        printf("Nothing to redo.\n");
        undo_log_free(&log);
        return 0;
    }

    int rc = 0;
    /* Re-apply in forward order so quarantine precedes move */
    for (size_t i = 0; i < log.count; i++) {
        const undo_record_t *r = &log.items[i];
        if (r->state != UNDO_STATE_RESTORED || strcmp(r->batch_id, latest_batch) != 0) {
            continue;
        }
        if (r->op == UNDO_OP_QUARANTINE) {
            char qpath[HAVEN_MAX_PATH];
            undo_format_qpath(qdir, r->qid, qpath, sizeof(qpath));
            if (undo_move_path(r->orig_path, qpath, NULL) != 0) {
                fprintf(stderr, "redo: failed to re-quarantine '%s'\n", r->orig_path);
                rc = -1;
                continue;
            }
            if (undo_log_append_state(qdir, r->qid, UNDO_STATE_ACTIVE) == 0) {
                undo_emit_fs_event("quarantine", r->orig_path, r->size_bytes, r->qid);
                printf("Redid quarantine: '%s'\n", r->orig_path);
            }
        } else {
            if (undo_move_path(r->orig_path, r->dst_path, NULL) != 0) {
                fprintf(stderr, "redo: failed to re-move '%s' -> '%s'\n", r->orig_path,
                        r->dst_path);
                rc = -1;
                continue;
            }
            if (undo_log_append_state(qdir, r->qid, UNDO_STATE_ACTIVE) == 0) {
                undo_emit_fs_event("move", r->dst_path, r->size_bytes, r->qid);
                printf("Redid move: '%s' -> '%s'\n", r->orig_path, r->dst_path);
            }
        }
    }

    undo_log_free(&log);
    return rc;
}

#include "clean/clean_internal.h"
#include "clean/sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static clean_ctx_t *g_nftw_ctx = NULL;

static bool path_has_prefix_dir(const char *path, const char *prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0) {
        return false;
    }
    return path[plen] == '\0' || path[plen] == '/';
}

bool clean_is_protected_root(const char *real_path) {
    static const char *const protected_roots[] = {
        "/bin",  "/sbin", "/lib",  "/lib64", "/usr",     "/etc",
        "/boot", "/dev",  "/proc", "/sys",   "/var/lib",
    };
    if (real_path == NULL || strcmp(real_path, "/") == 0) {
        return true;
    }
    for (size_t i = 0; i < sizeof(protected_roots) / sizeof(protected_roots[0]); i++) {
        if (path_has_prefix_dir(real_path, protected_roots[i])) {
            return true;
        }
    }
    return false;
}

const char *clean_category_name(clean_category_t cat) {
    switch (cat) {
    case CLEAN_CAT_TEMP:
        return "Temp";
    case CLEAN_CAT_CACHE:
        return "Cache";
    case CLEAN_CAT_DUPLICATE:
        return "Duplicate";
    case CLEAN_CAT_STALE:
        return "Stale";
    case CLEAN_CAT_ZERO_BYTE:
        return "Zero-byte";
    default:
        return "None";
    }
}

const char *clean_tier_name(clean_tier_t tier) {
    switch (tier) {
    case CLEAN_TIER_SAFE:
        return "SAFE";
    case CLEAN_TIER_CAUTION:
        return "CAUTION";
    case CLEAN_TIER_SENSITIVE:
        return "SENSITIVE";
    case CLEAN_TIER_BLOCKED:
        return "BLOCKED";
    default:
        return "UNKNOWN";
    }
}

const char *clean_age_band_label(clean_age_band_t band) {
    switch (band) {
    case CLEAN_AGE_UNDER_1D:
        return "Under 1 day";
    case CLEAN_AGE_1_6D:
        return "1 to 6 days";
    case CLEAN_AGE_1_4W:
        return "1 to 4 weeks";
    case CLEAN_AGE_1_6M:
        return "1 to 6 months";
    case CLEAN_AGE_OVER_6M:
        return "Over 6 months";
    default:
        return "Unknown";
    }
}

void clean_format_duration(uint64_t seconds, char *buf, size_t buf_sz) {
    if (seconds < 60ULL) {
        snprintf(buf, buf_sz, "%llu sec%s", (unsigned long long)seconds, seconds == 1 ? "" : "s");
    } else if (seconds < 3600ULL) {
        uint64_t mins = seconds / 60ULL;
        snprintf(buf, buf_sz, "%llu min%s", (unsigned long long)mins, mins == 1 ? "" : "s");
    } else if (seconds < 86400ULL) {
        uint64_t hrs = seconds / 3600ULL;
        snprintf(buf, buf_sz, "%llu hour%s", (unsigned long long)hrs, hrs == 1 ? "" : "s");
    } else if (seconds < 7ULL * 86400ULL) {
        uint64_t days = seconds / 86400ULL;
        snprintf(buf, buf_sz, "%llu day%s", (unsigned long long)days, days == 1 ? "" : "s");
    } else if (seconds < 30ULL * 86400ULL) {
        uint64_t weeks = seconds / (7ULL * 86400ULL);
        snprintf(buf, buf_sz, "%llu week%s", (unsigned long long)weeks, weeks == 1 ? "" : "s");
    } else if (seconds < 365ULL * 86400ULL) {
        uint64_t months = seconds / (30ULL * 86400ULL);
        snprintf(buf, buf_sz, "%llu month%s", (unsigned long long)months, months == 1 ? "" : "s");
    } else {
        uint64_t years = seconds / (365ULL * 86400ULL);
        snprintf(buf, buf_sz, "%llu year%s", (unsigned long long)years, years == 1 ? "" : "s");
    }
}

void clean_format_bytes(uint64_t bytes, char *buf, size_t buf_sz) {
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

static clean_age_band_t classify_age_band(uint64_t age_sec) {
    if (age_sec < 86400ULL) {
        return CLEAN_AGE_UNDER_1D;
    }
    if (age_sec < 7ULL * 86400ULL) {
        return CLEAN_AGE_1_6D;
    }
    if (age_sec < 30ULL * 86400ULL) {
        return CLEAN_AGE_1_4W;
    }
    if (age_sec < 180ULL * 86400ULL) {
        return CLEAN_AGE_1_6M;
    }
    return CLEAN_AGE_OVER_6M;
}

static bool add_symlink(clean_ctx_t *ctx, const char *link_path, const char *target_real) {
    if (ctx->symlink_count == ctx->symlink_cap) {
        size_t new_cap = (ctx->symlink_cap == 0) ? 64 : ctx->symlink_cap * 2;
        clean_symlink_t *tmp = realloc(ctx->symlinks, new_cap * sizeof(*tmp));
        if (tmp == NULL) {
            return false;
        }
        ctx->symlinks = tmp;
        ctx->symlink_cap = new_cap;
    }
    char *lp = strdup(link_path);
    char *tr = strdup(target_real);
    if (lp == NULL || tr == NULL) {
        free(lp);
        free(tr);
        return false;
    }
    ctx->symlinks[ctx->symlink_count].link_path = lp;
    ctx->symlinks[ctx->symlink_count].target_real = tr;
    ctx->symlink_count++;
    return true;
}

static bool add_entry(clean_ctx_t *ctx, const clean_entry_t *src) {
    if (ctx->entry_count == ctx->entry_cap) {
        size_t new_cap = (ctx->entry_cap == 0) ? 256 : ctx->entry_cap * 2;
        clean_entry_t *tmp = realloc(ctx->entries, new_cap * sizeof(*tmp));
        if (tmp == NULL) {
            return false;
        }
        ctx->entries = tmp;
        ctx->entry_cap = new_cap;
    }
    ctx->entries[ctx->entry_count++] = *src;
    return true;
}

static int nftw_visitor(const char *fpath, const struct stat *sb, int typeflag,
                        struct FTW *ftwbuf) {
    clean_ctx_t *ctx = g_nftw_ctx;
    if (ctx == NULL) {
        return FTW_STOP;
    }

    if (typeflag == FTW_D || typeflag == FTW_DNR) {
        char real_dir[HAVEN_MAX_PATH];
        if (realpath(fpath, real_dir) != NULL) {
            if (clean_is_protected_root(real_dir)) {
                return FTW_SKIP_SUBTREE;
            }
            if (ctx->quarantine_real[0] != '\0' &&
                path_has_prefix_dir(real_dir, ctx->quarantine_real)) {
                return FTW_SKIP_SUBTREE;
            }
        }
        if (typeflag == FTW_D && ctx->opts.max_depth >= 0 && ftwbuf->level >= ctx->opts.max_depth) {
            return FTW_SKIP_SUBTREE;
        }
        return FTW_CONTINUE;
    }

    if (ctx->opts.max_depth >= 0 && ftwbuf->level > ctx->opts.max_depth) {
        return FTW_CONTINUE;
    }

    if (typeflag == FTW_SL) {
        char target[HAVEN_MAX_PATH];
        if (realpath(fpath, target) != NULL) {
            (void)add_symlink(ctx, fpath, target);
        }
        return FTW_CONTINUE;
    }

    if (typeflag != FTW_F) {
        return FTW_CONTINUE;
    }

    ctx->total_files_seen++;

    clean_entry_t entry;
    memset(&entry, 0, sizeof(entry));

    struct statx stx;
    memset(&stx, 0, sizeof(stx));
    bool have_statx =
        (statx(AT_FDCWD, fpath, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_BTIME, &stx) == 0);

    if (have_statx) {
        entry.size = stx.stx_size;
        entry.dev = sb->st_dev;
        entry.ino = (ino_t)stx.stx_ino;
        entry.mode = stx.stx_mode;
        entry.uid = stx.stx_uid;
        entry.nlink = stx.stx_nlink;
        entry.mtime_sec = (time_t)stx.stx_mtime.tv_sec;
        entry.atime_sec = (time_t)stx.stx_atime.tv_sec;
        if ((stx.stx_mask & STATX_BTIME) != 0 && stx.stx_btime.tv_sec > 0) {
            entry.btime_sec = (time_t)stx.stx_btime.tv_sec;
        } else {
            time_t csec = (time_t)stx.stx_ctime.tv_sec;
            entry.btime_sec = (csec < entry.mtime_sec) ? csec : entry.mtime_sec;
        }
    } else {
        entry.size = (uint64_t)sb->st_size;
        entry.dev = sb->st_dev;
        entry.ino = sb->st_ino;
        entry.mode = sb->st_mode;
        entry.uid = sb->st_uid;
        entry.nlink = sb->st_nlink;
        entry.mtime_sec = sb->st_mtime;
        entry.atime_sec = sb->st_atime;
        entry.btime_sec = (sb->st_ctime < sb->st_mtime) ? sb->st_ctime : sb->st_mtime;
    }

    entry.age_sec =
        (ctx->now_sec > entry.btime_sec) ? (uint64_t)(ctx->now_sec - entry.btime_sec) : 0ULL;
    entry.last_used_sec =
        (ctx->now_sec > entry.atime_sec) ? (uint64_t)(ctx->now_sec - entry.atime_sec) : 0ULL;
    entry.age_band = classify_age_band(entry.age_sec);

    entry.path = strdup(fpath);
    char resolved[HAVEN_MAX_PATH];
    if (realpath(fpath, resolved) != NULL) {
        entry.real_path = strdup(resolved);
    } else {
        entry.real_path = strdup(fpath);
    }

    if (entry.path == NULL || entry.real_path == NULL || !add_entry(ctx, &entry)) {
        free(entry.path);
        free(entry.real_path);
        return FTW_STOP;
    }

    return FTW_CONTINUE;
}

static bool same_inode(const clean_entry_t *a, const clean_entry_t *b) {
    return a->dev == b->dev && a->ino == b->ino;
}

static int cmp_entry_by_size_inode(const void *pa, const void *pb) {
    const clean_entry_t *a = (const clean_entry_t *)pa;
    const clean_entry_t *b = (const clean_entry_t *)pb;
    if (a->size != b->size) {
        return (a->size < b->size) ? -1 : 1;
    }
    if (a->dev != b->dev) {
        return (a->dev < b->dev) ? -1 : 1;
    }
    if (a->ino != b->ino) {
        return (a->ino < b->ino) ? -1 : 1;
    }
    return strcmp(a->path, b->path);
}

static int cmp_idx_by_prefix_hash(const void *pa, const void *pb) {
    size_t ia = *(const size_t *)pa;
    size_t ib = *(const size_t *)pb;
    const clean_entry_t *a = &g_nftw_ctx->entries[ia];
    const clean_entry_t *b = &g_nftw_ctx->entries[ib];
    int c = memcmp(a->prefix_hash, b->prefix_hash, HAVEN_SHA256_DIGEST_SIZE);
    if (c != 0) {
        return c;
    }
    if (a->dev != b->dev) {
        return (a->dev < b->dev) ? -1 : 1;
    }
    if (a->ino != b->ino) {
        return (a->ino < b->ino) ? -1 : 1;
    }
    return strcmp(a->path, b->path);
}

static int cmp_idx_by_full_hash_keeper(const void *pa, const void *pb) {
    size_t ia = *(const size_t *)pa;
    size_t ib = *(const size_t *)pb;
    const clean_entry_t *a = &g_nftw_ctx->entries[ia];
    const clean_entry_t *b = &g_nftw_ctx->entries[ib];
    int c = memcmp(a->full_hash, b->full_hash, HAVEN_SHA256_DIGEST_SIZE);
    if (c != 0) {
        return c;
    }
    /* Keeper order: oldest birth time, then shortest path, then lexicographical */
    if (a->btime_sec != b->btime_sec) {
        return (a->btime_sec < b->btime_sec) ? -1 : 1;
    }
    size_t la = strlen(a->path);
    size_t lb = strlen(b->path);
    if (la != lb) {
        return (la < lb) ? -1 : 1;
    }
    return strcmp(a->path, b->path);
}

static size_t count_distinct_inodes_slice(const clean_ctx_t *ctx, const size_t *idxs, size_t len) {
    size_t distinct = 0;
    for (size_t i = 0; i < len; i++) {
        bool seen = false;
        for (size_t j = 0; j < i; j++) {
            if (same_inode(&ctx->entries[idxs[i]], &ctx->entries[idxs[j]])) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            distinct++;
        }
    }
    return distinct;
}

static void detect_duplicates(clean_ctx_t *ctx) {
    if (ctx->entry_count < 2) {
        return;
    }

    qsort(ctx->entries, ctx->entry_count, sizeof(clean_entry_t), cmp_entry_by_size_inode);

    size_t *stage2_idxs = malloc(ctx->entry_count * sizeof(size_t));
    size_t *stage3_idxs = malloc(ctx->entry_count * sizeof(size_t));
    if (stage2_idxs == NULL || stage3_idxs == NULL) {
        free(stage2_idxs);
        free(stage3_idxs);
        return;
    }

    g_nftw_ctx = ctx;
    uint32_t next_group_id = 1;

    size_t i = 0;
    while (i < ctx->entry_count) {
        uint64_t sz = ctx->entries[i].size;
        size_t j = i + 1;
        while (j < ctx->entry_count && ctx->entries[j].size == sz) {
            j++;
        }

        size_t group_len = j - i;
        if (sz > 0 && group_len >= 2) {
            /* Check if there are at least 2 distinct inodes in this size group */
            size_t distinct_inodes = 1;
            for (size_t k = i + 1; k < j; k++) {
                if (!same_inode(&ctx->entries[k - 1], &ctx->entries[k])) {
                    distinct_inodes++;
                    break;
                }
            }

            if (distinct_inodes >= 2) {
                /* Stage 2: 4 KB prefix hash */
                size_t s2_count = 0;
                for (size_t k = i; k < j; k++) {
                    if (k > i && same_inode(&ctx->entries[k - 1], &ctx->entries[k]) &&
                        ctx->entries[k - 1].has_prefix_hash) {
                        memcpy(ctx->entries[k].prefix_hash, ctx->entries[k - 1].prefix_hash,
                               HAVEN_SHA256_DIGEST_SIZE);
                        ctx->entries[k].has_prefix_hash = true;
                        stage2_idxs[s2_count++] = k;
                    } else if (haven_sha256_file(ctx->entries[k].path, CLEAN_PREFIX_HASH_BYTES,
                                                 ctx->entries[k].prefix_hash)) {
                        ctx->entries[k].has_prefix_hash = true;
                        stage2_idxs[s2_count++] = k;
                    }
                }

                qsort(stage2_idxs, s2_count, sizeof(size_t), cmp_idx_by_prefix_hash);

                size_t p = 0;
                while (p < s2_count) {
                    size_t q = p + 1;
                    while (q < s2_count && memcmp(ctx->entries[stage2_idxs[p]].prefix_hash,
                                                  ctx->entries[stage2_idxs[q]].prefix_hash,
                                                  HAVEN_SHA256_DIGEST_SIZE) == 0) {
                        q++;
                    }

                    size_t p_len = q - p;
                    if (p_len >= 2 &&
                        count_distinct_inodes_slice(ctx, &stage2_idxs[p], p_len) >= 2) {
                        /* Stage 3: Full-content SHA-256 */
                        size_t s3_count = 0;
                        for (size_t k = p; k < q; k++) {
                            size_t idx = stage2_idxs[k];
                            if (sz <= CLEAN_PREFIX_HASH_BYTES) {
                                memcpy(ctx->entries[idx].full_hash, ctx->entries[idx].prefix_hash,
                                       HAVEN_SHA256_DIGEST_SIZE);
                                ctx->entries[idx].has_full_hash = true;
                                stage3_idxs[s3_count++] = idx;
                            } else if (k > p &&
                                       same_inode(&ctx->entries[stage2_idxs[k - 1]],
                                                  &ctx->entries[idx]) &&
                                       ctx->entries[stage2_idxs[k - 1]].has_full_hash) {
                                memcpy(ctx->entries[idx].full_hash,
                                       ctx->entries[stage2_idxs[k - 1]].full_hash,
                                       HAVEN_SHA256_DIGEST_SIZE);
                                ctx->entries[idx].has_full_hash = true;
                                stage3_idxs[s3_count++] = idx;
                            } else if (haven_sha256_file(ctx->entries[idx].path, 0,
                                                         ctx->entries[idx].full_hash)) {
                                ctx->entries[idx].has_full_hash = true;
                                stage3_idxs[s3_count++] = idx;
                            }
                        }

                        qsort(stage3_idxs, s3_count, sizeof(size_t), cmp_idx_by_full_hash_keeper);

                        size_t r = 0;
                        while (r < s3_count) {
                            size_t s = r + 1;
                            while (s < s3_count && memcmp(ctx->entries[stage3_idxs[r]].full_hash,
                                                          ctx->entries[stage3_idxs[s]].full_hash,
                                                          HAVEN_SHA256_DIGEST_SIZE) == 0) {
                                s++;
                            }

                            size_t r_len = s - r;
                            if (r_len >= 2 &&
                                count_distinct_inodes_slice(ctx, &stage3_idxs[r], r_len) >= 2) {
                                size_t keeper_idx = stage3_idxs[r];
                                ctx->entries[keeper_idx].is_dup_keeper = true;
                                ctx->entries[keeper_idx].dup_group_id = next_group_id;

                                for (size_t k = r + 1; k < s; k++) {
                                    size_t d_idx = stage3_idxs[k];
                                    ctx->entries[d_idx].dup_group_id = next_group_id;
                                    if (same_inode(&ctx->entries[d_idx],
                                                   &ctx->entries[keeper_idx])) {
                                        /* Hardlink to keeper: do not treat as duplicate */
                                        ctx->entries[d_idx].is_dup_keeper = true;
                                    } else {
                                        ctx->entries[d_idx].category = CLEAN_CAT_DUPLICATE;
                                    }
                                }
                                ctx->dup_groups_found++;
                                next_group_id++;
                            }
                            r = s;
                        }
                    }
                    p = q;
                }
            }
        }
        i = j;
    }

    g_nftw_ctx = NULL;
    free(stage2_idxs);
    free(stage3_idxs);
}

static const char *path_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    return (slash != NULL) ? slash + 1 : path;
}

static bool ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    if (slen < suflen) {
        return false;
    }
    return strcmp(s + slen - suflen, suffix) == 0;
}

static bool is_temp_filename(const char *name) {
    if (ends_with(name, ".tmp") || ends_with(name, "~") || ends_with(name, ".swp") ||
        ends_with(name, ".swo") || ends_with(name, ".bak")) {
        return true;
    }
    if (strcmp(name, ".DS_Store") == 0 || strcmp(name, "Thumbs.db") == 0) {
        return true;
    }
    if (strcmp(name, "core") == 0) {
        return true;
    }
    if (strncmp(name, "core.", 5) == 0 && name[5] >= '0' && name[5] <= '9') {
        return true;
    }
    return false;
}

static bool is_in_cache_dir(const char *path) {
    return strstr(path, "/.cache/") != NULL || strstr(path, "/__pycache__/") != NULL;
}

static int compute_score(const clean_entry_t *e) {
    int score = 0;
    switch (e->category) {
    case CLEAN_CAT_TEMP:
        score = 65;
        break;
    case CLEAN_CAT_CACHE:
        score = 60;
        break;
    case CLEAN_CAT_ZERO_BYTE:
        score = 55;
        break;
    case CLEAN_CAT_DUPLICATE:
        score = 45;
        break;
    case CLEAN_CAT_STALE:
        score = 30;
        break;
    default:
        return 0;
    }

    switch (e->age_band) {
    case CLEAN_AGE_UNDER_1D:
        score += 0;
        break;
    case CLEAN_AGE_1_6D:
        score += 10;
        break;
    case CLEAN_AGE_1_4W:
        score += 20;
        break;
    case CLEAN_AGE_1_6M:
        score += 30;
        break;
    case CLEAN_AGE_OVER_6M:
        score += 35;
        break;
    default:
        break;
    }

    const char *p = (e->real_path != NULL) ? e->real_path : e->path;
    if (strstr(p, "/.ssh/") != NULL || strstr(p, "/.gnupg/") != NULL ||
        strstr(p, "/.git/") != NULL) {
        score -= 20;
    } else if (strstr(p, "/Downloads/") != NULL || strstr(p, "/tmp/") != NULL ||
               is_in_cache_dir(p)) {
        score += 5;
    }

    if (score < 0) {
        score = 0;
    }
    if (score > 100) {
        score = 100;
    }
    return score;
}

static void classify_and_score(clean_ctx_t *ctx) {
    uint64_t stale_threshold_sec = (uint64_t)ctx->opts.stale_days * 86400ULL;

    for (size_t i = 0; i < ctx->entry_count; i++) {
        clean_entry_t *e = &ctx->entries[i];
        const char *base = path_basename(e->path);
        const char *match_path = (e->real_path != NULL) ? e->real_path : e->path;

        if (is_temp_filename(base)) {
            e->category = CLEAN_CAT_TEMP;
        } else if (is_in_cache_dir(match_path)) {
            e->category = CLEAN_CAT_CACHE;
        } else if (e->size == 0) {
            e->category = CLEAN_CAT_ZERO_BYTE;
        } else if (e->category == CLEAN_CAT_DUPLICATE) {
            /* Keep duplicate tag unless overruled by temp/cache/zero-byte */
        } else if (!e->is_dup_keeper && e->last_used_sec >= stale_threshold_sec) {
            e->category = CLEAN_CAT_STALE;
        } else {
            e->category = CLEAN_CAT_NONE;
        }

        if (e->category != CLEAN_CAT_NONE) {
            e->score = compute_score(e);
        }
    }
}

int clean_scan_tree(clean_ctx_t *ctx) {
    struct stat root_st;
    if (stat(ctx->opts.target_dir, &root_st) != 0) {
        fprintf(stderr, "smartclean: cannot stat '%s': %s\n", ctx->opts.target_dir,
                strerror(errno));
        return -1;
    }
    if (!S_ISDIR(root_st.st_mode)) {
        fprintf(stderr, "smartclean: '%s' is not a directory\n", ctx->opts.target_dir);
        return -1;
    }
    ctx->root_dev = root_st.st_dev;

    if (realpath(ctx->opts.target_dir, ctx->root_real) == NULL) {
        snprintf(ctx->root_real, sizeof(ctx->root_real), "%s", ctx->opts.target_dir);
    }
    if (clean_is_protected_root(ctx->root_real)) {
        fprintf(stderr, "smartclean: refused to scan protected OS directory '%s'\n",
                ctx->root_real);
        return -1;
    }

    const char *home = getenv("HOME");
    if (home != NULL) {
        char qpath[HAVEN_MAX_PATH];
        snprintf(qpath, sizeof(qpath), "%s/.haven/quarantine", home);
        if (realpath(qpath, ctx->quarantine_real) == NULL) {
            snprintf(ctx->quarantine_real, sizeof(ctx->quarantine_real), "%s", qpath);
        }
    }

    g_nftw_ctx = ctx;
    int rc = nftw(ctx->root_real, nftw_visitor, 32, FTW_PHYS | FTW_ACTIONRETVAL);
    g_nftw_ctx = NULL;
    if (rc != 0) {
        fprintf(stderr, "smartclean: traversal error on '%s'\n", ctx->opts.target_dir);
        return -1;
    }

    detect_duplicates(ctx);
    classify_and_score(ctx);
    return 0;
}

void clean_free_ctx(clean_ctx_t *ctx) {
    for (size_t i = 0; i < ctx->entry_count; i++) {
        free(ctx->entries[i].path);
        free(ctx->entries[i].real_path);
    }
    free(ctx->entries);
    for (size_t i = 0; i < ctx->symlink_count; i++) {
        free(ctx->symlinks[i].link_path);
        free(ctx->symlinks[i].target_real);
    }
    free(ctx->symlinks);
    memset(ctx, 0, sizeof(*ctx));
}

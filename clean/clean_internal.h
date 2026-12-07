#ifndef HAVEN_CLEAN_INTERNAL_H
#define HAVEN_CLEAN_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "clean/sha256.h"
#include "haven_types.h"

#define CLEAN_PREFIX_HASH_BYTES 4096U
#define CLEAN_DEFAULT_THRESHOLD 50
#define CLEAN_DEFAULT_STALE_DAYS 30
#define CLEAN_CONFIRM_TIMEOUT_MS 60000

typedef enum {
    CLEAN_CAT_NONE = 0,
    CLEAN_CAT_TEMP = 1,
    CLEAN_CAT_CACHE = 2,
    CLEAN_CAT_DUPLICATE = 3,
    CLEAN_CAT_STALE = 4,
    CLEAN_CAT_ZERO_BYTE = 5,
    CLEAN_CAT_COUNT = 6
} clean_category_t;

typedef enum {
    CLEAN_TIER_SAFE = 0,
    CLEAN_TIER_CAUTION = 1,
    CLEAN_TIER_SENSITIVE = 2,
    CLEAN_TIER_BLOCKED = 3
} clean_tier_t;

typedef enum {
    CLEAN_AGE_UNDER_1D = 0,
    CLEAN_AGE_1_6D = 1,
    CLEAN_AGE_1_4W = 2,
    CLEAN_AGE_1_6M = 3,
    CLEAN_AGE_OVER_6M = 4,
    CLEAN_AGE_BAND_COUNT = 5
} clean_age_band_t;

typedef struct {
    char *path;
    char *real_path;
    uint64_t size;
    dev_t dev;
    ino_t ino;
    mode_t mode;
    uid_t uid;
    nlink_t nlink;
    time_t btime_sec;
    time_t mtime_sec;
    time_t atime_sec;
    uint64_t age_sec;
    uint64_t last_used_sec;
    clean_age_band_t age_band;
    clean_category_t category;
    clean_tier_t tier;
    int score;
    char reason[256];
    uint8_t prefix_hash[HAVEN_SHA256_DIGEST_SIZE];
    uint8_t full_hash[HAVEN_SHA256_DIGEST_SIZE];
    bool has_prefix_hash;
    bool has_full_hash;
    uint32_t dup_group_id;
    bool is_dup_keeper;
    bool selected;
} clean_entry_t;

typedef struct {
    char *link_path;
    char *target_real;
} clean_symlink_t;

typedef struct {
    const char *target_dir;
    bool apply;
    bool show_recent;
    bool include_sensitive;
    bool assume_yes;
    bool scan_refs;
    bool summary_only;
    int threshold;
    int stale_days;
    int max_depth;
} clean_opts_t;

typedef struct {
    clean_opts_t opts;
    clean_entry_t *entries;
    size_t entry_count;
    size_t entry_cap;
    clean_symlink_t *symlinks;
    size_t symlink_count;
    size_t symlink_cap;
    dev_t root_dev;
    char root_real[HAVEN_MAX_PATH];
    char quarantine_real[HAVEN_MAX_PATH];
    time_t now_sec;
    uid_t current_uid;
    uint64_t total_files_seen;
    uint64_t category_bytes[CLEAN_CAT_COUNT];
    size_t category_counts[CLEAN_CAT_COUNT];
    size_t dup_groups_found;
} clean_ctx_t;

/* clean_scan.c */
int clean_scan_tree(clean_ctx_t *ctx);
void clean_free_ctx(clean_ctx_t *ctx);
const char *clean_category_name(clean_category_t cat);
const char *clean_tier_name(clean_tier_t tier);
const char *clean_age_band_label(clean_age_band_t band);
void clean_format_duration(uint64_t seconds, char *buf, size_t buf_sz);
void clean_format_bytes(uint64_t bytes, char *buf, size_t buf_sz);
bool clean_is_protected_root(const char *real_path);

/* clean_impact.c */
typedef struct clean_proc_index clean_proc_index_t;

void clean_run_impact_checks(clean_ctx_t *ctx);
bool clean_is_file_in_use(dev_t dev, ino_t ino, const char *real_path, pid_t *pid_out,
                          char *comm_out, size_t comm_sz);
clean_proc_index_t *clean_proc_index_create(void);
bool clean_proc_index_lookup(const clean_proc_index_t *idx, dev_t dev, ino_t ino,
                             const char *real_path, pid_t *pid_out, char *comm_out, size_t comm_sz);
void clean_proc_index_free(clean_proc_index_t *idx);

#endif /* HAVEN_CLEAN_INTERNAL_H */

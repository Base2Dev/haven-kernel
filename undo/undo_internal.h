#ifndef HAVEN_UNDO_INTERNAL_H
#define HAVEN_UNDO_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "haven_types.h"

/*
 * undo/undo_internal.h — Internal Quarantine & Metadata Log Structures
 *
 * Responsibility:
 *   Shared internal helpers between `undo/quarantine.c` and `undo/undo_cmds.c`.
 *   Notice per DEVELOPMENT_RULES.md: `undo/` never includes `sched/` or `clean/`,
 *   keeping the dependency graph strictly acyclic.
 */

typedef enum {
    UNDO_OP_QUARANTINE = 0, /* Item moved into ~/.haven/quarantine/<qid> */
    UNDO_OP_MOVE = 1        /* Non-destructive or post-quarantine mv (orig_path -> dst_path) */
} undo_op_type_t;

typedef enum {
    UNDO_STATE_ACTIVE = 0,   /* Available for `undo` */
    UNDO_STATE_RESTORED = 1, /* Already undone (available for `redo`) */
    UNDO_STATE_PURGED = 2    /* Permanently deleted from quarantine */
} undo_item_state_t;

typedef struct {
    undo_op_type_t op;
    undo_item_state_t state;
    char qid[256];      /* Unique ID: <timestamp>_<name> (or move_<ts>_<seq>) */
    char batch_id[128]; /* Groups items from a single smartclean / rm / mv */
    char orig_path[HAVEN_MAX_PATH];
    char dst_path[HAVEN_MAX_PATH]; /* Used for UNDO_OP_MOVE (where src was moved to) */
    char cmd[256];
    time_t timestamp;
    uint64_t size_bytes;
    mode_t mode;
    uid_t uid;
    gid_t gid;
    dev_t dev;
    bool is_dir;
    bool is_symlink;
} undo_record_t;

typedef struct {
    undo_record_t *items;
    size_t count;
    size_t cap;
} undo_log_t;

/* Resolves the quarantine directory (~/.haven/quarantine or $HAVEN_QUARANTINE_DIR) and ensures it
 * exists. */
int undo_ensure_quarantine_dir(char *qdir_out, size_t qdir_sz);

/* Converts `path` into an absolute normalized path (works even if leaf does not exist yet). */
int undo_resolve_abs_path(const char *path, char *abs_out, size_t abs_sz);

/* Builds `<qdir>/<qid>` cleanly. */
void undo_format_qpath(const char *qdir, const char *qid, char *out, size_t out_sz);

/* Generates a unique batch ID (e.g. "rm_1732100012_1"). */
void undo_next_batch_id(const char *prefix, char *out, size_t out_sz);

/* Loads the full metadata log, applying state-change records so each entry reflects current state.
 */
int undo_log_load(const char *qdir, undo_log_t *log);
void undo_log_free(undo_log_t *log);

/* Appends a state transition (RESTORED / PURGED / ACTIVE) for `qid` and calls fsync(). */
int undo_log_append_state(const char *qdir, const char *qid, undo_item_state_t new_state);

/* Appends a MOVE record (for reversible `mv`) and calls fsync(). */
int undo_log_append_move(const char *qdir, const char *src_abs, const char *dst_abs,
                         const char *cmd_ctx, const char *batch_id, mode_t mode, uid_t uid,
                         gid_t gid, dev_t dev, uint64_t size_bytes, bool is_dir, bool is_symlink,
                         char *qid_out, size_t qid_out_sz);

/* Moves `src` to `dst`, using rename() on same filesystem and copy+unlink fallback across st_dev.
 */
int undo_move_path(const char *src, const char *dst, bool *was_cross_fs_out);

/* Recursively creates parent directories for `target_path` (like `mkdir -p $(dirname path)`). */
int undo_mkdir_parents(const char *target_path, mode_t mode);

/* Recursively deletes a file or directory (used by `undo --purge`). */
int undo_remove_recursive(const char *path);

/* Recursively computes total byte size of a file or directory. */
uint64_t undo_calc_size(const char *path);

/* Emits a structured `fs` event via haven_emit_event(). */
void undo_emit_fs_event(const char *action, const char *path, uint64_t bytes, const char *qid);

#endif /* HAVEN_UNDO_INTERNAL_H */

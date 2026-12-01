#ifndef HAVEN_UNDO_H
#define HAVEN_UNDO_H

/*
 * Quarantine & Undo C API contract (Owned by Developer A).
 * Included by clean/ so smartclean --apply delegates all removals here.
 */

/*
 * Atomically moves target_path to ~/.haven/quarantine/, logs metadata, and
 * emits an `fs` event. batch_id groups multiple files from a single smartclean
 * run so `undo` reverses the whole batch.
 * Returns 0 on success, -errno on failure.
 */
int haven_quarantine_path(const char *target_path, const char *command_context,
                          const char *batch_id);

/* Shell builtin entry points (Owned by Dev A) */
int builtin_rm(int argc, char **argv);
int builtin_mv(int argc, char **argv);
int builtin_undo(int argc, char **argv);
int builtin_redo(int argc, char **argv);

#endif /* HAVEN_UNDO_H */

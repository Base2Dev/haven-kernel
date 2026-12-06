#include "clean/clean.h"
#include "shell/event_bus.h"
#include "undo/undo.h"
#include "undo/undo_internal.h"

#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * tests/test_undo.c — Comprehensive C Tests for Quarantine, Undo, Redo & Edge Cases
 *
 * Covers Proposal Section 6.3 and 11.1–11.2:
 *   - Reversible rm for files, symlinks, and recursive directories
 *   - Recursive directory byte size logging
 *   - Same-second name collision disambiguation (<timestamp>_<name>)
 *   - Missing parent directory recreation on undo
 *   - Occupied destination auto-suffix restoration on undo
 *   - Reversible mv (both non-overwriting and overwriting)
 *   - redo after undo
 *   - undo --list and undo --purge
 *   - smartclean --apply integration with real haven_quarantine_path()
 *   - Crash consistency: quarantine log survives forced SIGKILL of a child process
 */

static unsigned long g_fs_events = 0;

static void count_fs_events(const char *json_line, void *userdata) {
    (void)userdata;
    if (strstr(json_line, "\"type\":\"fs\"") != NULL) {
        g_fs_events++;
    }
}

static void write_file_str(const char *path, const char *data) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    size_t len = strlen(data);
    if (len > 0) {
        assert(write(fd, data, len) == (ssize_t)len);
    }
    close(fd);
}

static void read_file_str(const char *path, char *buf, size_t buf_sz) {
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    ssize_t r = read(fd, buf, buf_sz - 1);
    assert(r >= 0);
    buf[r] = '\0';
    close(fd);
}

static bool path_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static void test_rm_and_undo_file_and_dir(const char *work, const char *qdir) {
    char f1[512], proj[512], sub[600], f2[700];
    snprintf(f1, sizeof(f1), "%s/notes.txt", work);
    snprintf(proj, sizeof(proj), "%s/project", work);
    snprintf(sub, sizeof(sub), "%s/project/src", work);
    snprintf(f2, sizeof(f2), "%s/project/src/main.c", work);

    write_file_str(f1, "important notes");
    assert(mkdir(proj, 0755) == 0);
    assert(mkdir(sub, 0755) == 0);
    write_file_str(f2, "int main(void) { return 0; }\n");

    /* Removing dir without -r must fail */
    char *rm_dir_no_r[] = {"rm", proj, NULL};
    assert(builtin_rm(2, rm_dir_no_r) != 0);
    assert(path_exists(proj));

    /* rm -r project/ (note trailing slash) -> quarantines whole directory */
    char proj_slash[600];
    snprintf(proj_slash, sizeof(proj_slash), "%s/", proj);
    char *rm_dir[] = {"rm", "-r", proj_slash, NULL};
    assert(builtin_rm(3, rm_dir) == 0);
    assert(!path_exists(proj));

    /* Verify recursive byte size was logged accurately */
    undo_log_t log;
    assert(undo_log_load(qdir, &log) == 0);
    assert(log.count >= 1);
    assert(log.items[log.count - 1].is_dir == true);
    assert(log.items[log.count - 1].size_bytes == strlen("int main(void) { return 0; }\n"));
    undo_log_free(&log);

    /* undo restores the entire directory tree */
    char *undo_cmd[] = {"undo", NULL};
    assert(builtin_undo(1, undo_cmd) == 0);
    assert(path_exists(f2));
    char buf[128];
    read_file_str(f2, buf, sizeof(buf));
    assert(strcmp(buf, "int main(void) { return 0; }\n") == 0);

    /* redo re-quarantines project, then undo restores it again */
    char *redo_cmd[] = {"redo", NULL};
    assert(builtin_redo(1, redo_cmd) == 0);
    assert(!path_exists(proj));
    assert(builtin_undo(1, undo_cmd) == 0);
    assert(path_exists(f2));

    /* Clean up */
    assert(undo_remove_recursive(proj) == 0);
    unlink(f1);
    printf("  [PASS] rm -r / undo / redo + recursive directory size logging\n");
}

static void test_collisions_missing_parent_and_occupied_restore(const char *work,
                                                                const char *qdir) {
    /* 1. Name collision: two files named dup.txt in different folders */
    char d1[512], d2[512], p1[600], p2[600];
    snprintf(d1, sizeof(d1), "%s/d1", work);
    snprintf(d2, sizeof(d2), "%s/d2", work);
    snprintf(p1, sizeof(p1), "%s/dup.txt", d1);
    snprintf(p2, sizeof(p2), "%s/dup.txt", d2);
    assert(mkdir(d1, 0755) == 0);
    assert(mkdir(d2, 0755) == 0);
    write_file_str(p1, "first");
    write_file_str(p2, "second");

    char *rm1[] = {"rm", p1, NULL};
    char *rm2[] = {"rm", p2, NULL};
    assert(builtin_rm(2, rm1) == 0);
    assert(builtin_rm(2, rm2) == 0);
    assert(!path_exists(p1) && !path_exists(p2));

    undo_log_t log;
    assert(undo_log_load(qdir, &log) == 0);
    assert(log.count >= 2);
    const char *qid1 = log.items[log.count - 2].qid;
    const char *qid2 = log.items[log.count - 1].qid;
    assert(strcmp(qid1, qid2) != 0);

    /* Delete parent dir d1 before restoring p1 -> undo <id> must recreate d1! */
    assert(rmdir(d1) == 0);
    assert(!path_exists(d1));

    char qid1_copy[256];
    snprintf(qid1_copy, sizeof(qid1_copy), "%s", qid1);
    undo_log_free(&log);

    char *undo_specific[] = {"undo", qid1_copy, NULL};
    assert(builtin_undo(2, undo_specific) == 0);
    assert(path_exists(p1));
    char buf[64];
    read_file_str(p1, buf, sizeof(buf));
    assert(strcmp(buf, "first") == 0);

    /* Create a new file at p2 before undoing p2 -> undo must restore with .restored suffix */
    write_file_str(p2, "new occupant");
    char *undo_latest[] = {"undo", NULL};
    assert(builtin_undo(1, undo_latest) == 0);

    char suffixed[700];
    snprintf(suffixed, sizeof(suffixed), "%s.restored", p2);
    assert(path_exists(p2));
    assert(path_exists(suffixed));
    read_file_str(p2, buf, sizeof(buf));
    assert(strcmp(buf, "new occupant") == 0);
    read_file_str(suffixed, buf, sizeof(buf));
    assert(strcmp(buf, "second") == 0);

    char *list_cmd[] = {"undo", "--list", NULL};
    assert(builtin_undo(2, list_cmd) == 0);

    assert(undo_remove_recursive(d1) == 0);
    assert(undo_remove_recursive(d2) == 0);
    printf("  [PASS] Name collisions, missing parent dir recreation, & occupied restore suffix\n");
}

static void test_reversible_mv(const char *work) {
    char src[512], dst[512], buf[128];
    snprintf(src, sizeof(src), "%s/src.txt", work);
    snprintf(dst, sizeof(dst), "%s/dst.txt", work);

    /* Case A: non-overwriting mv -> undo moves back */
    write_file_str(src, "alpha");
    char *mv1[] = {"mv", src, dst, NULL};
    assert(builtin_mv(3, mv1) == 0);
    assert(!path_exists(src) && path_exists(dst));

    char *undo_cmd[] = {"undo", NULL};
    assert(builtin_undo(1, undo_cmd) == 0);
    assert(path_exists(src) && !path_exists(dst));
    read_file_str(src, buf, sizeof(buf));
    assert(strcmp(buf, "alpha") == 0);

    /* Case B: overwriting mv -> quarantines dst first, then undo restores BOTH src and old dst */
    write_file_str(dst, "original dst");
    assert(builtin_mv(3, mv1) == 0);
    assert(!path_exists(src) && path_exists(dst));
    read_file_str(dst, buf, sizeof(buf));
    assert(strcmp(buf, "alpha") == 0);

    assert(builtin_undo(1, undo_cmd) == 0);
    assert(path_exists(src) && path_exists(dst));
    read_file_str(src, buf, sizeof(buf));
    assert(strcmp(buf, "alpha") == 0);
    read_file_str(dst, buf, sizeof(buf));
    assert(strcmp(buf, "original dst") == 0);

    unlink(src);
    unlink(dst);
    printf("  [PASS] Reversible mv (both non-overwriting and overwriting)\n");
}

static void test_smartclean_integration_and_purge(const char *work, const char *qdir) {
    char sc_dir[512], junk[600];
    snprintf(sc_dir, sizeof(sc_dir), "%s/sc_dir", work);
    snprintf(junk, sizeof(junk), "%s/build_cache.tmp", sc_dir);
    assert(mkdir(sc_dir, 0755) == 0);
    write_file_str(junk, "temporary build artifact");

    char *sc_argv[] = {"smartclean", "--apply", "--yes", "--show-recent",
                       "--no-refs",  sc_dir,    NULL};
    assert(smartclean_cmd_main(6, sc_argv) == 0);
    assert(!path_exists(junk));

    /* Undo reverses smartclean --apply */
    char *undo_cmd[] = {"undo", NULL};
    assert(builtin_undo(1, undo_cmd) == 0);
    assert(path_exists(junk));

    /* Re-quarantine and purge */
    char *rm_cmd[] = {"rm", junk, NULL};
    assert(builtin_rm(2, rm_cmd) == 0);
    assert(!path_exists(junk));

    char *purge_cmd[] = {"undo", "--purge", "0", NULL};
    assert(builtin_undo(3, purge_cmd) == 0);

    /* After purge, undo must fail / not restore purged item */
    undo_log_t log;
    assert(undo_log_load(qdir, &log) == 0);
    for (size_t i = 0; i < log.count; i++) {
        assert(log.items[i].state == UNDO_STATE_PURGED);
    }
    undo_log_free(&log);

    assert(undo_remove_recursive(sc_dir) == 0);
    printf("  [PASS] smartclean --apply -> undo integration & undo --purge\n");
}

static void test_sigkill_crash_survival(const char *work) {
    char victim[512];
    snprintf(victim, sizeof(victim), "%s/crash_survivor.txt", work);
    write_file_str(victim, "must survive kill -9");

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        char *rm_cmd[] = {"rm", victim, NULL};
        assert(builtin_rm(2, rm_cmd) == 0);
        /* Simulate immediate forced shell kill before clean shutdown */
        raise(SIGKILL);
        _exit(1);
    }

    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    assert(!path_exists(victim));

    /* A fresh process/undo call must read the fsync'd log and restore the file */
    char *undo_cmd[] = {"undo", NULL};
    assert(builtin_undo(1, undo_cmd) == 0);
    assert(path_exists(victim));
    char buf[64];
    read_file_str(victim, buf, sizeof(buf));
    assert(strcmp(buf, "must survive kill -9") == 0);

    unlink(victim);
    printf("  [PASS] Metadata log survives forced SIGKILL (fsync durability)\n");
}

int main(void) {
    printf("[test_undo] Running quarantine & undo integration tests...\n");
    setenv("HAVEN_NO_SOCK", "1", 1);
    setenv("HAVEN_UNDO_NONINTERACTIVE", "1", 1);

    char work_tpl[] = "/tmp/haven_undo_work_XXXXXX";
    char *work = mkdtemp(work_tpl);
    assert(work != NULL);

    char qdir_tpl[] = "/tmp/haven_undo_q_XXXXXX";
    char *qdir = mkdtemp(qdir_tpl);
    assert(qdir != NULL);
    setenv("HAVEN_QUARANTINE_DIR", qdir, 1);

    event_bus_init();
    event_bus_set_sink(count_fs_events, NULL);

    test_rm_and_undo_file_and_dir(work, qdir);
    test_collisions_missing_parent_and_occupied_restore(work, qdir);
    test_reversible_mv(work);
    test_smartclean_integration_and_purge(work, qdir);
    test_sigkill_crash_survival(work);

    assert(g_fs_events >= 10);

    event_bus_shutdown();
    assert(undo_remove_recursive(work) == 0);
    assert(undo_remove_recursive(qdir) == 0);

    printf("[test_undo] All undo & quarantine tests passed!\n");
    return 0;
}

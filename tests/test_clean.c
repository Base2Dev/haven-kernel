#include "clean/clean.h"

#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void haven_stub_set_quarantine_dir(const char *dir);
void haven_stub_set_quiet(int quiet);
unsigned long haven_stub_event_count(void);
unsigned long haven_stub_quarantine_count(void);

static void write_bytes_file(const char *path, const char *data, size_t len, mode_t mode,
                             int age_days) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    assert(fd >= 0);
    if (len > 0) {
        ssize_t w = write(fd, data, len);
        assert(w == (ssize_t)len);
    }
    close(fd);

    if (age_days > 0) {
        struct timespec times[2];
        time_t past = time(NULL) - (time_t)age_days * 86400;
        times[0].tv_sec = past;
        times[0].tv_nsec = 0;
        times[1].tv_sec = past;
        times[1].tv_nsec = 0;
        assert(utimensat(AT_FDCWD, path, times, 0) == 0);
    }
}

static bool file_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static void write_all(int fd, const char *s) {
    size_t len = strlen(s);
    ssize_t w = write(fd, s, len);
    assert(w == (ssize_t)len);
}

static bool pty_wait_for_text(int pty_fd, const char *needle, int timeout_ms) {
    char acc[16384];
    size_t pos = 0;
    acc[0] = '\0';

    int elapsed = 0;
    while (elapsed < timeout_ms) {
        struct pollfd pfd;
        pfd.fd = pty_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int rc = poll(&pfd, 1, 20);
        if (rc > 0 && (pfd.revents & POLLIN) != 0) {
            char tmp[1024];
            ssize_t r = read(pty_fd, tmp, sizeof(tmp));
            if (r > 0) {
                size_t copy_n = (size_t)r;
                if (pos + copy_n >= sizeof(acc)) {
                    copy_n = sizeof(acc) - 1 - pos;
                }
                if (copy_n > 0) {
                    memcpy(acc + pos, tmp, copy_n);
                    pos += copy_n;
                    acc[pos] = '\0';
                }
                if (strstr(acc, needle) != NULL) {
                    return true;
                }
            }
        }
        elapsed += 20;
    }
    return false;
}

/*
 * Tests interactive double confirmation, bare 'y' rejection, wrong count rejection,
 * timeout cancellation, and live TOCTOU modification guard using a POSIX PTY.
 */
static void test_interactive_pty_and_toctou(const char *qdir) {
    char root_tpl[] = "/tmp/haven_pty_test_XXXXXX";
    char *root = mkdtemp(root_tpl);
    assert(root != NULL);

    char f1[512], f2[512], fdup1[512], fdup2[512];
    snprintf(f1, sizeof(f1), "%s/one.tmp", root);
    snprintf(f2, sizeof(f2), "%s/two.tmp", root);
    snprintf(fdup1, sizeof(fdup1), "%s/orig.txt", root);
    snprintf(fdup2, sizeof(fdup2), "%s/copy.txt", root);

    write_bytes_file(f1, "temp1", 5, 0644, 10);
    write_bytes_file(f2, "temp2", 5, 0644, 10);
    write_bytes_file(fdup1, "same payload bytes", 18, 0644, 20);
    write_bytes_file(fdup2, "same payload bytes", 18, 0644, 5);

    /* Case A: Reject bare 'y' at Confirmation 2 */
    int pty_m = posix_openpt(O_RDWR | O_NOCTTY);
    assert(pty_m >= 0);
    assert(grantpt(pty_m) == 0);
    assert(unlockpt(pty_m) == 0);
    char *sname = ptsname(pty_m);
    assert(sname != NULL);

    pid_t cpid = fork();
    assert(cpid >= 0);
    if (cpid == 0) {
        int sfd = open(sname, O_RDWR);
        assert(sfd >= 0);
        dup2(sfd, STDIN_FILENO);
        dup2(sfd, STDOUT_FILENO);
        close(sfd);
        close(pty_m);
        haven_stub_set_quarantine_dir(qdir);
        char *argv[] = {"smartclean", "--apply", "--show-recent", "--threshold", "40", "--no-refs",
                        root,         NULL};
        int rc = smartclean_cmd_main(7, argv);
        _exit(rc == 0 ? 0 : 1);
    }

    /* Confirm 1: no category exclusion, reject CAUTION dup ('n'), type 'yes', then bare 'y' at
     * Confirm 2 */
    assert(pty_wait_for_text(pty_m, "Exclude any categories?", 3000));
    write_all(pty_m, "\n");
    assert(pty_wait_for_text(pty_m, "Include this file?", 3000));
    write_all(pty_m, "n\n");
    assert(pty_wait_for_text(pty_m, "Type 'yes' to continue:", 3000));
    write_all(pty_m, "yes\n");
    assert(pty_wait_for_text(pty_m, "Type 'CLEAN 2'", 3000));
    write_all(pty_m, "y\n");

    int st = 0;
    assert(waitpid(cpid, &st, 0) == cpid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    close(pty_m);
    /* Both files must still exist because bare 'y' cancelled Confirm 2 */
    assert(file_exists(f1));
    assert(file_exists(f2));

    /* Case B: Timeout cancels Confirmation 1 */
    pty_m = posix_openpt(O_RDWR | O_NOCTTY);
    assert(pty_m >= 0 && grantpt(pty_m) == 0 && unlockpt(pty_m) == 0);
    sname = ptsname(pty_m);
    cpid = fork();
    assert(cpid >= 0);
    if (cpid == 0) {
        int sfd = open(sname, O_RDWR);
        dup2(sfd, STDIN_FILENO);
        dup2(sfd, STDOUT_FILENO);
        close(sfd);
        close(pty_m);
        setenv("HAVEN_CLEAN_TIMEOUT_MS", "150", 1);
        haven_stub_set_quarantine_dir(qdir);
        char *argv[] = {"smartclean", "--apply", "--show-recent", "--threshold", "40", "--no-refs",
                        root,         NULL};
        _exit(smartclean_cmd_main(7, argv) == 0 ? 0 : 1);
    }
    /* Do not send anything -> Confirm 1 times out cleanly */
    assert(waitpid(cpid, &st, 0) == cpid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    close(pty_m);
    assert(file_exists(f1));

    /* Case C: Exact 'CLEAN 2' + TOCTOU guard skips f2 when f2 is modified before Confirm 2
     * completes */
    pty_m = posix_openpt(O_RDWR | O_NOCTTY);
    assert(pty_m >= 0 && grantpt(pty_m) == 0 && unlockpt(pty_m) == 0);
    sname = ptsname(pty_m);
    cpid = fork();
    assert(cpid >= 0);
    if (cpid == 0) {
        int sfd = open(sname, O_RDWR);
        dup2(sfd, STDIN_FILENO);
        dup2(sfd, STDOUT_FILENO);
        close(sfd);
        close(pty_m);
        haven_stub_set_quarantine_dir(qdir);
        char *argv[] = {"smartclean", "--apply", "--show-recent", "--threshold", "40", "--no-refs",
                        root,         NULL};
        _exit(smartclean_cmd_main(7, argv) == 0 ? 0 : 1);
    }

    /* Advance deterministically through Confirmation 1, then modify f2 BEFORE sending CLEAN 2 */
    assert(pty_wait_for_text(pty_m, "Exclude any categories?", 3000));
    write_all(pty_m, "\n");
    assert(pty_wait_for_text(pty_m, "Include this file?", 3000));
    write_all(pty_m, "n\n");
    assert(pty_wait_for_text(pty_m, "Type 'yes' to continue:", 3000));
    write_all(pty_m, "yes\n");
    assert(pty_wait_for_text(pty_m, "Type 'CLEAN 2'", 3000));

    write_bytes_file(f2, "modified after scan!", 20, 0644, 10);
    write_all(pty_m, "CLEAN 2\n");

    assert(waitpid(cpid, &st, 0) == cpid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    close(pty_m);

    /* f1 should be quarantined, f2 MUST be skipped by TOCTOU guard, duplicates untouched */
    assert(!file_exists(f1));
    assert(file_exists(f2));
    assert(file_exists(fdup1));
    assert(file_exists(fdup2));

    unlink(f2);
    unlink(fdup1);
    unlink(fdup2);
    rmdir(root);
    printf("  [PASS] Interactive PTY confirmation, timeout, and TOCTOU guard checks\n");
}

int main(void) {
    printf("[test_clean] Starting standalone smartclean test...\n");
    haven_stub_set_quiet(1);

    char root_tpl[] = "/tmp/haven_clean_test_XXXXXX";
    char *root = mkdtemp(root_tpl);
    assert(root != NULL);

    char qdir_tpl[] = "/tmp/haven_clean_q_XXXXXX";
    char *qdir = mkdtemp(qdir_tpl);
    assert(qdir != NULL);
    haven_stub_set_quarantine_dir(qdir);

    char p_tmp[512], p_zero[512], p_dup1[512], p_dup2[512], p_hard[512];
    char p_exec[512], p_secret[512], p_open[512], p_sym_target[512], p_sym_link[512];

    snprintf(p_tmp, sizeof(p_tmp), "%s/scratch.tmp", root);
    snprintf(p_zero, sizeof(p_zero), "%s/empty.dat", root);
    snprintf(p_dup1, sizeof(p_dup1), "%s/report.txt", root);
    snprintf(p_dup2, sizeof(p_dup2), "%s/report_copy.txt", root);
    snprintf(p_hard, sizeof(p_hard), "%s/report_hardlink.txt", root);
    snprintf(p_exec, sizeof(p_exec), "%s/helper.sh", root);
    snprintf(p_secret, sizeof(p_secret), "%s/.env", root);
    snprintf(p_open, sizeof(p_open), "%s/inuse.tmp", root);
    snprintf(p_sym_target, sizeof(p_sym_target), "%s/stale_target.log", root);
    snprintf(p_sym_link, sizeof(p_sym_link), "%s/link_to_target", root);

    /* SAFE items */
    write_bytes_file(p_tmp, "temp data", 9, 0644, 10);
    write_bytes_file(p_zero, "", 0, 0644, 10);

    /* Duplicates + Hardlink */
    const char *dup_content = "identical report content for staged sha256 verification";
    write_bytes_file(p_dup1, dup_content, strlen(dup_content), 0644, 20);
    write_bytes_file(p_dup2, dup_content, strlen(dup_content), 0644, 5);
    assert(link(p_dup1, p_hard) == 0);

    /* SENSITIVE items */
    write_bytes_file(p_exec, "#!/bin/sh\necho hi\n", 18, 0755, 40);
    write_bytes_file(p_secret, "SECRET_KEY=123\n", 15, 0600, 40);

    /* CAUTION symlink target */
    write_bytes_file(p_sym_target, "old log", 7, 0644, 45);
    assert(symlink(p_sym_target, p_sym_link) == 0);

    /* BLOCKED in-use file */
    write_bytes_file(p_open, "locked by fd", 12, 0644, 10);
    int held_fd = open(p_open, O_RDONLY);
    assert(held_fd >= 0);

    /* 1. Dry-run must leave all files intact and emit scan_result events */
    char *dry_argv[] = {"smartclean", "--dry-run", "--show-recent", "--no-refs", root, NULL};
    assert(smartclean_cmd_main(5, dry_argv) == 0);
    assert(file_exists(p_tmp));
    assert(file_exists(p_zero));
    assert(haven_stub_event_count() > 0);
    assert(haven_stub_quarantine_count() == 0);

    /* 2. Protected system paths (/etc and /) and invalid numeric flags must be refused */
    char *sys_argv[] = {"smartclean", "--dry-run", "/etc", NULL};
    assert(smartclean_cmd_main(3, sys_argv) != 0);
    char *root_argv[] = {"smartclean", "--dry-run", "/", NULL};
    assert(smartclean_cmd_main(3, root_argv) != 0);
    char *bad_thresh[] = {"smartclean", "--threshold", "abc", root, NULL};
    assert(smartclean_cmd_main(4, bad_thresh) != 0);
    char *bad_depth[] = {"smartclean", "--max-depth", "abc", root, NULL};
    assert(smartclean_cmd_main(4, bad_depth) != 0);
    char *bad_stale[] = {"smartclean", "--stale-days", "5xyz", root, NULL};
    assert(smartclean_cmd_main(4, bad_stale) != 0);

    /* 3. Non-interactive --apply without --yes must fail (when stdin is not a tty) */
    if (!isatty(STDIN_FILENO)) {
        char *apply_no_yes[] = {"smartclean", "--apply", "--show-recent", "--no-refs", root, NULL};
        assert(smartclean_cmd_main(5, apply_no_yes) != 0);
        assert(file_exists(p_tmp));
    }

    /* 4. --apply --yes cleans ONLY SAFE items (tmp, zero), preserves CAUTION/SENSITIVE/BLOCKED */
    char *apply_yes[] = {"smartclean", "--apply", "--yes", "--show-recent",
                         "--no-refs",  root,      NULL};
    assert(smartclean_cmd_main(6, apply_yes) == 0);

    assert(!file_exists(p_tmp));
    assert(!file_exists(p_zero));
    assert(file_exists(p_dup1));
    assert(file_exists(p_dup2));
    assert(file_exists(p_hard));
    assert(file_exists(p_exec));
    assert(file_exists(p_secret));
    assert(file_exists(p_sym_target));
    assert(file_exists(p_open));
    assert(haven_stub_quarantine_count() == 2);

    close(held_fd);

    /* 5. mmap-ed file must be BLOCKED even after closing its fd */
    char p_mmap[512];
    snprintf(p_mmap, sizeof(p_mmap), "%s/mapped.tmp", root);
    write_bytes_file(p_mmap, "mmap locked payload", 19, 0644, 10);
    int mfd = open(p_mmap, O_RDONLY);
    assert(mfd >= 0);
    void *mptr = mmap(NULL, 19, PROT_READ, MAP_PRIVATE, mfd, 0);
    assert(mptr != MAP_FAILED);
    close(mfd);
    assert(smartclean_cmd_main(6, apply_yes) == 0);
    assert(file_exists(p_mmap));
    munmap(mptr, 19);
    unlink(p_mmap);

    /* 6. Interactive PTY double confirmation + timeout + TOCTOU guard */
    test_interactive_pty_and_toctou(qdir);

    /* Cleanup temp directories */
    unlink(p_dup1);
    unlink(p_dup2);
    unlink(p_hard);
    unlink(p_exec);
    unlink(p_secret);
    unlink(p_sym_link);
    unlink(p_sym_target);
    unlink(p_open);
    rmdir(root);

    char rm_cmd[600];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf %s", qdir);
    (void)system(rm_cmd);

    printf("[test_clean] All smartclean checks passed!\n");
    return 0;
}

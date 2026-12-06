#include "undo/undo.h"
#include "undo/undo_internal.h"
#include "events.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * undo/quarantine.c — Atomic Quarantine Storage & Crash-Safe Metadata Log
 *
 * Responsibility:
 *   - Manages ~/.haven/quarantine/ (or $HAVEN_QUARANTINE_DIR for isolated tests).
 *   - Implements `haven_quarantine_path()` used by both `rm`/`mv` and Dev B's
 *     `smartclean --apply`.
 *   - Uses `rename()` for O(1) atomic moves on the same filesystem, falling
 *     back to recursive copy + unlink when `st_dev` differs (EXDEV).
 *   - Persists metadata in an append-only log (`metadata.log`) flushed with
 *     `fsync()` so a crash or SIGKILL never corrupts earlier records.
 */

static unsigned long g_qid_seq = 0;

static int mkdir_p_dir(const char *dir, mode_t mode) {
    if (dir == NULL || dir[0] == '\0') {
        return -EINVAL;
    }
    char tmp[HAVEN_MAX_PATH];
    snprintf(tmp, sizeof(tmp), "%.*s", (int)(sizeof(tmp) - 1), dir);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }

    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -errno;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -errno;
    }
    return 0;
}

int undo_mkdir_parents(const char *target_path, mode_t mode) {
    if (target_path == NULL || target_path[0] == '\0') {
        return -EINVAL;
    }
    char tmp[HAVEN_MAX_PATH];
    snprintf(tmp, sizeof(tmp), "%.*s", (int)(sizeof(tmp) - 1), target_path);
    char *slash = strrchr(tmp, '/');
    if (slash == NULL || slash == tmp) {
        return 0;
    }
    *slash = '\0';
    return mkdir_p_dir(tmp, mode);
}

int undo_ensure_quarantine_dir(char *qdir_out, size_t qdir_sz) {
    if (qdir_out == NULL || qdir_sz == 0) {
        return -EINVAL;
    }
    const char *override = getenv("HAVEN_QUARANTINE_DIR");
    if (override != NULL && override[0] != '\0') {
        snprintf(qdir_out, qdir_sz, "%.*s", (int)(qdir_sz - 1), override);
    } else {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0') {
            return -ENOENT;
        }
        snprintf(qdir_out, qdir_sz, "%s/.haven/quarantine", home);
    }
    size_t len = strlen(qdir_out);
    while (len > 1 && qdir_out[len - 1] == '/') {
        qdir_out[--len] = '\0';
    }
    return mkdir_p_dir(qdir_out, 0700);
}

int undo_resolve_abs_path(const char *path, char *abs_out, size_t abs_sz) {
    if (path == NULL || path[0] == '\0' || abs_out == NULL || abs_sz == 0) {
        return -EINVAL;
    }

    char clean[HAVEN_MAX_PATH];
    snprintf(clean, sizeof(clean), "%.*s", (int)(sizeof(clean) - 1), path);
    size_t clen = strlen(clean);
    while (clen > 1 && clean[clen - 1] == '/') {
        clean[--clen] = '\0';
    }

    /* Separate parent directory and leaf name so symlinks themselves aren't dereferenced */
    const char *slash = strrchr(clean, '/');
    char parent_dir[HAVEN_MAX_PATH];
    const char *leaf = NULL;
    if (slash == NULL) {
        snprintf(parent_dir, sizeof(parent_dir), ".");
        leaf = clean;
    } else if (slash == clean) {
        snprintf(parent_dir, sizeof(parent_dir), "/");
        leaf = slash + 1;
    } else {
        size_t plen = (size_t)(slash - clean);
        if (plen >= sizeof(parent_dir)) {
            return -ENAMETOOLONG;
        }
        memcpy(parent_dir, clean, plen);
        parent_dir[plen] = '\0';
        leaf = slash + 1;
    }

    if (leaf[0] == '\0' && strcmp(clean, "/") == 0) {
        snprintf(abs_out, abs_sz, "/");
        return 0;
    }

    char real_parent[HAVEN_MAX_PATH];
    if (realpath(parent_dir, real_parent) == NULL) {
        /* Fallback: combine cwd if relative */
        if (clean[0] == '/') {
            snprintf(abs_out, abs_sz, "%.*s", (int)(abs_sz - 1), clean);
            return 0;
        }
        char cwd[HAVEN_MAX_PATH];
        if (getcwd(cwd, sizeof(cwd)) == NULL) {
            return -errno;
        }
        snprintf(abs_out, abs_sz, "%s/%s", cwd, clean);
        return 0;
    }

    if (strcmp(leaf, ".") == 0) {
        snprintf(abs_out, abs_sz, "%.*s", (int)(abs_sz - 1), real_parent);
    } else if (strcmp(real_parent, "/") == 0) {
        snprintf(abs_out, abs_sz, "/%s", leaf);
    } else {
        snprintf(abs_out, abs_sz, "%s/%s", real_parent, leaf);
    }
    return 0;
}

void undo_format_qpath(const char *qdir, const char *qid, char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s/%s", qdir, qid);
}

void undo_next_batch_id(const char *prefix, char *out, size_t out_sz) {
    g_qid_seq++;
    snprintf(out, out_sz, "%s_%lld_%ld_%lu", (prefix != NULL) ? prefix : "op",
             (long long)time(NULL), (long)getpid(), g_qid_seq);
}

uint64_t undo_calc_size(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) {
        return (uint64_t)st.st_size;
    }

    uint64_t total = 0;
    DIR *dir = opendir(path);
    if (dir == NULL) {
        return 0;
    }
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[HAVEN_MAX_PATH];
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        total += undo_calc_size(child);
    }
    closedir(dir);
    return total;
}

int undo_remove_recursive(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return -errno;
    }
    if (!S_ISDIR(st.st_mode)) {
        return (unlink(path) == 0) ? 0 : -errno;
    }

    DIR *dir = opendir(path);
    if (dir == NULL) {
        return -errno;
    }
    int rc = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[HAVEN_MAX_PATH];
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        int crc = undo_remove_recursive(child);
        if (crc != 0) {
            rc = crc;
        }
    }
    closedir(dir);
    if (rc != 0) {
        return rc;
    }
    return (rmdir(path) == 0) ? 0 : -errno;
}

static int copy_file_contents(const char *src, const char *dst, mode_t mode) {
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) {
        return -errno;
    }
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_EXCL, mode & 0777);
    if (out_fd < 0) {
        int err = -errno;
        close(in_fd);
        return err;
    }

    char buf[65536];
    for (;;) {
        ssize_t r = read(in_fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = -errno;
            close(in_fd);
            close(out_fd);
            (void)unlink(dst);
            return err;
        }
        if (r == 0) {
            break;
        }
        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(out_fd, buf + off, (size_t)r - off);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                int err = -errno;
                close(in_fd);
                close(out_fd);
                (void)unlink(dst);
                return err;
            }
            off += (size_t)w;
        }
    }

    (void)fchmod(out_fd, mode & 07777);
    (void)fsync(out_fd);
    close(in_fd);
    close(out_fd);
    return 0;
}

static int copy_recursive(const char *src, const char *dst) {
    struct stat st;
    if (lstat(src, &st) != 0) {
        return -errno;
    }

    if (S_ISLNK(st.st_mode)) {
        char target[HAVEN_MAX_PATH];
        ssize_t r = readlink(src, target, sizeof(target) - 1);
        if (r < 0) {
            return -errno;
        }
        target[r] = '\0';
        return (symlink(target, dst) == 0) ? 0 : -errno;
    }

    if (S_ISREG(st.st_mode)) {
        return copy_file_contents(src, dst, st.st_mode);
    }

    if (S_ISDIR(st.st_mode)) {
        if (mkdir(dst, 0700) != 0) {
            return -errno;
        }
        DIR *dir = opendir(src);
        if (dir == NULL) {
            int err = -errno;
            (void)rmdir(dst);
            return err;
        }
        struct dirent *de;
        int rc = 0;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            char c_src[HAVEN_MAX_PATH];
            char c_dst[HAVEN_MAX_PATH];
            snprintf(c_src, sizeof(c_src), "%s/%s", src, de->d_name);
            snprintf(c_dst, sizeof(c_dst), "%s/%s", dst, de->d_name);
            rc = copy_recursive(c_src, c_dst);
            if (rc != 0) {
                break;
            }
        }
        closedir(dir);
        if (rc != 0) {
            (void)undo_remove_recursive(dst);
            return rc;
        }
        (void)chmod(dst, st.st_mode & 07777);
        return 0;
    }

    return -ENOTSUP;
}

int undo_move_path(const char *src, const char *dst, bool *was_cross_fs_out) {
    if (was_cross_fs_out != NULL) {
        *was_cross_fs_out = false;
    }
    if (src == NULL || dst == NULL) {
        return -EINVAL;
    }

    /* Check st_dev up front when possible, and also handle EXDEV from rename() */
    struct stat st_src;
    if (lstat(src, &st_src) != 0) {
        return -errno;
    }

    char dst_parent[HAVEN_MAX_PATH];
    snprintf(dst_parent, sizeof(dst_parent), "%.*s", (int)(sizeof(dst_parent) - 1), dst);
    char *slash = strrchr(dst_parent, '/');
    if (slash != NULL) {
        if (slash == dst_parent) {
            dst_parent[1] = '\0';
        } else {
            *slash = '\0';
        }
    } else {
        snprintf(dst_parent, sizeof(dst_parent), ".");
    }

    struct stat st_dst_dir;
    bool cross_fs = false;
    if (stat(dst_parent, &st_dst_dir) == 0 && st_src.st_dev != st_dst_dir.st_dev) {
        cross_fs = true;
    }

    if (!cross_fs) {
        if (rename(src, dst) == 0) {
            return 0;
        }
        if (errno != EXDEV) {
            return -errno;
        }
        cross_fs = true;
    }

    if (was_cross_fs_out != NULL) {
        *was_cross_fs_out = true;
    }
    int rc = copy_recursive(src, dst);
    if (rc != 0) {
        return rc;
    }
    return undo_remove_recursive(src);
}

/*
 * Log line encoding:
 *   Fields are separated by '\t', and any '\', '\t', '\n', '\r' inside strings
 *   are escaped as \\, \t, \n, \r so every entry is strictly one physical line.
 */
static void log_escape(char *dst, size_t dst_sz, const char *src) {
    if (dst_sz == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t pos = 0;
    for (const char *p = src; *p != '\0' && pos + 2 < dst_sz; p++) {
        if (*p == '\\' || *p == '\t' || *p == '\n' || *p == '\r') {
            dst[pos++] = '\\';
            if (*p == '\t') {
                dst[pos++] = 't';
            } else if (*p == '\n') {
                dst[pos++] = 'n';
            } else if (*p == '\r') {
                dst[pos++] = 'r';
            } else {
                dst[pos++] = '\\';
            }
        } else {
            dst[pos++] = *p;
        }
    }
    dst[pos] = '\0';
}

static void log_unescape(char *dst, size_t dst_sz, const char *src) {
    if (dst_sz == 0) {
        return;
    }
    size_t pos = 0;
    for (const char *p = src; *p != '\0' && pos + 1 < dst_sz; p++) {
        if (*p == '\\' && p[1] != '\0') {
            p++;
            if (*p == 't') {
                dst[pos++] = '\t';
            } else if (*p == 'n') {
                dst[pos++] = '\n';
            } else if (*p == 'r') {
                dst[pos++] = '\r';
            } else {
                dst[pos++] = *p;
            }
        } else {
            dst[pos++] = *p;
        }
    }
    dst[pos] = '\0';
}

static int append_log_line_fsync(const char *qdir, const char *line) {
    char log_path[HAVEN_MAX_PATH];
    snprintf(log_path, sizeof(log_path), "%s/metadata.log", qdir);

    int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        return -errno;
    }

    size_t len = strlen(line);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, line + off, len - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = -errno;
            close(fd);
            return err;
        }
        off += (size_t)w;
    }

    if (fsync(fd) != 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    close(fd);
    return 0;
}

static const char *state_to_str(undo_item_state_t st) {
    switch (st) {
    case UNDO_STATE_ACTIVE:
        return "ACTIVE";
    case UNDO_STATE_RESTORED:
        return "RESTORED";
    case UNDO_STATE_PURGED:
        return "PURGED";
    default:
        return "ACTIVE";
    }
}

static undo_item_state_t str_to_state(const char *s) {
    if (strcmp(s, "RESTORED") == 0) {
        return UNDO_STATE_RESTORED;
    }
    if (strcmp(s, "PURGED") == 0) {
        return UNDO_STATE_PURGED;
    }
    return UNDO_STATE_ACTIVE;
}

static int append_record_entry(const char *qdir, const undo_record_t *rec) {
    char esc_qid[512];
    char esc_batch[256];
    char esc_orig[HAVEN_MAX_PATH];
    char esc_dst[HAVEN_MAX_PATH];
    char esc_cmd[512];
    log_escape(esc_qid, sizeof(esc_qid), rec->qid);
    log_escape(esc_batch, sizeof(esc_batch), rec->batch_id);
    log_escape(esc_orig, sizeof(esc_orig), rec->orig_path);
    log_escape(esc_dst, sizeof(esc_dst), rec->dst_path);
    log_escape(esc_cmd, sizeof(esc_cmd), rec->cmd);

    char line[HAVEN_MAX_PATH * 2 + 2048];
    int n = snprintf(line, sizeof(line),
                     "ENTRY\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%lld\t%llu\t%o\t%u\t%u\t%llu\t%d\t%d\n",
                     (rec->op == UNDO_OP_MOVE) ? "MOVE" : "QUARANTINE", state_to_str(rec->state),
                     esc_qid, esc_batch, esc_orig, esc_dst, esc_cmd, (long long)rec->timestamp,
                     (unsigned long long)rec->size_bytes, (unsigned int)(rec->mode & 07777),
                     (unsigned int)rec->uid, (unsigned int)rec->gid, (unsigned long long)rec->dev,
                     rec->is_dir ? 1 : 0, rec->is_symlink ? 1 : 0);
    if (n < 0 || (size_t)n >= sizeof(line)) {
        return -ENAMETOOLONG;
    }
    return append_log_line_fsync(qdir, line);
}

int undo_log_append_state(const char *qdir, const char *qid, undo_item_state_t new_state) {
    char esc_qid[512];
    log_escape(esc_qid, sizeof(esc_qid), qid);
    char line[768];
    snprintf(line, sizeof(line), "STATE\t%s\t%s\n", esc_qid, state_to_str(new_state));
    return append_log_line_fsync(qdir, line);
}

static bool log_has_qid(const undo_log_t *log, const char *qid) {
    for (size_t i = 0; i < log->count; i++) {
        if (strcmp(log->items[i].qid, qid) == 0) {
            return true;
        }
    }
    return false;
}

int undo_log_append_move(const char *qdir, const char *src_abs, const char *dst_abs,
                         const char *cmd_ctx, const char *batch_id, mode_t mode, uid_t uid,
                         gid_t gid, dev_t dev, uint64_t size_bytes, bool is_dir, bool is_symlink,
                         char *qid_out, size_t qid_out_sz) {
    undo_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.op = UNDO_OP_MOVE;
    rec.state = UNDO_STATE_ACTIVE;
    rec.timestamp = time(NULL);

    undo_log_t existing;
    (void)undo_log_load(qdir, &existing);
    do {
        g_qid_seq++;
        snprintf(rec.qid, sizeof(rec.qid), "move_%lld_%lu", (long long)rec.timestamp, g_qid_seq);
    } while (log_has_qid(&existing, rec.qid));
    undo_log_free(&existing);

    snprintf(rec.batch_id, sizeof(rec.batch_id), "%.*s", (int)(sizeof(rec.batch_id) - 1),
             (batch_id != NULL && batch_id[0] != '\0') ? batch_id : rec.qid);
    snprintf(rec.orig_path, sizeof(rec.orig_path), "%.*s", (int)(sizeof(rec.orig_path) - 1),
             src_abs);
    snprintf(rec.dst_path, sizeof(rec.dst_path), "%.*s", (int)(sizeof(rec.dst_path) - 1), dst_abs);
    snprintf(rec.cmd, sizeof(rec.cmd), "%.*s", (int)(sizeof(rec.cmd) - 1),
             (cmd_ctx != NULL) ? cmd_ctx : "mv");
    rec.size_bytes = size_bytes;
    rec.mode = mode;
    rec.uid = uid;
    rec.gid = gid;
    rec.dev = dev;
    rec.is_dir = is_dir;
    rec.is_symlink = is_symlink;

    if (qid_out != NULL && qid_out_sz > 0) {
        snprintf(qid_out, qid_out_sz, "%.*s", (int)(qid_out_sz - 1), rec.qid);
    }
    return append_record_entry(qdir, &rec);
}

static bool log_push(undo_log_t *log, const undo_record_t *rec) {
    if (log->count == log->cap) {
        size_t new_cap = (log->cap == 0) ? 32 : log->cap * 2;
        undo_record_t *tmp = realloc(log->items, new_cap * sizeof(*tmp));
        if (tmp == NULL) {
            return false;
        }
        log->items = tmp;
        log->cap = new_cap;
    }
    log->items[log->count++] = *rec;
    return true;
}

int undo_log_load(const char *qdir, undo_log_t *log) {
    memset(log, 0, sizeof(*log));
    char log_path[HAVEN_MAX_PATH];
    snprintf(log_path, sizeof(log_path), "%s/metadata.log", qdir);

    FILE *fp = fopen(log_path, "r");
    if (fp == NULL) {
        if (errno == ENOENT) {
            return 0;
        }
        return -errno;
    }

    char line[HAVEN_MAX_PATH * 2 + 2048];
    while (fgets(line, sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        /* Ignore truncated trailing line without newline if a crash happened mid-write */
        if (len == 0 || line[len - 1] != '\n') {
            continue;
        }
        line[--len] = '\0';

        char *fields[20];
        int nfields = 0;
        char *cur = line;
        while (nfields < 20) {
            fields[nfields++] = cur;
            char *tab = strchr(cur, '\t');
            if (tab == NULL) {
                break;
            }
            *tab = '\0';
            cur = tab + 1;
        }

        if (nfields == 3 && strcmp(fields[0], "STATE") == 0) {
            char qid[256];
            log_unescape(qid, sizeof(qid), fields[1]);
            undo_item_state_t st = str_to_state(fields[2]);
            for (size_t i = log->count; i > 0; i--) {
                if (strcmp(log->items[i - 1].qid, qid) == 0) {
                    log->items[i - 1].state = st;
                    break;
                }
            }
        } else if (nfields >= 16 && strcmp(fields[0], "ENTRY") == 0) {
            undo_record_t rec;
            memset(&rec, 0, sizeof(rec));
            rec.op = (strcmp(fields[1], "MOVE") == 0) ? UNDO_OP_MOVE : UNDO_OP_QUARANTINE;
            rec.state = str_to_state(fields[2]);
            log_unescape(rec.qid, sizeof(rec.qid), fields[3]);
            log_unescape(rec.batch_id, sizeof(rec.batch_id), fields[4]);
            log_unescape(rec.orig_path, sizeof(rec.orig_path), fields[5]);
            log_unescape(rec.dst_path, sizeof(rec.dst_path), fields[6]);
            log_unescape(rec.cmd, sizeof(rec.cmd), fields[7]);
            rec.timestamp = (time_t)strtoll(fields[8], NULL, 10);
            rec.size_bytes = (uint64_t)strtoull(fields[9], NULL, 10);
            rec.mode = (mode_t)strtoul(fields[10], NULL, 8);
            rec.uid = (uid_t)strtoul(fields[11], NULL, 10);
            rec.gid = (gid_t)strtoul(fields[12], NULL, 10);
            rec.dev = (dev_t)strtoull(fields[13], NULL, 10);
            rec.is_dir = (atoi(fields[14]) != 0);
            rec.is_symlink = (atoi(fields[15]) != 0);
            (void)log_push(log, &rec);
        }
    }

    fclose(fp);
    return 0;
}

void undo_log_free(undo_log_t *log) {
    if (log == NULL) {
        return;
    }
    free(log->items);
    memset(log, 0, sizeof(*log));
}

void undo_emit_fs_event(const char *action, const char *path, uint64_t bytes, const char *qid) {
    char esc_path[1024];
    char esc_qid[384];
    char payload[1600];
    haven_json_escape(esc_path, sizeof(esc_path), (path != NULL) ? path : "");
    haven_json_escape(esc_qid, sizeof(esc_qid), (qid != NULL) ? qid : "");
    snprintf(payload, sizeof(payload), "\"path\":\"%s\",\"bytes\":%llu,\"qid\":\"%s\"", esc_path,
             (unsigned long long)bytes, esc_qid);
    haven_emit_event(HAVEN_EVT_FS, action, payload);
}

static void generate_unique_qid(const char *qdir, time_t ts, const char *base_name, char *qid_out,
                                size_t qid_sz) {
    char safe_base[128];
    size_t pos = 0;
    for (const char *p = base_name; *p != '\0' && pos + 1 < sizeof(safe_base); p++) {
        safe_base[pos++] = (*p == '/' || *p == '\t' || *p == '\n') ? '_' : *p;
    }
    safe_base[pos] = '\0';
    if (safe_base[0] == '\0') {
        snprintf(safe_base, sizeof(safe_base), "item");
    }

    undo_log_t existing;
    (void)undo_log_load(qdir, &existing);

    /* Proposal spec: IDs of the form <timestamp>_<name>, disambiguating collisions */
    snprintf(qid_out, qid_sz, "%lld_%s", (long long)ts, safe_base);
    char candidate[HAVEN_MAX_PATH];
    undo_format_qpath(qdir, qid_out, candidate, sizeof(candidate));
    struct stat st;
    if (!log_has_qid(&existing, qid_out) && lstat(candidate, &st) != 0 && errno == ENOENT) {
        undo_log_free(&existing);
        return;
    }

    for (unsigned long attempt = 1; attempt < 100000UL; attempt++) {
        snprintf(qid_out, qid_sz, "%lld_%lu_%s", (long long)ts, attempt, safe_base);
        undo_format_qpath(qdir, qid_out, candidate, sizeof(candidate));
        if (!log_has_qid(&existing, qid_out) && lstat(candidate, &st) != 0 && errno == ENOENT) {
            undo_log_free(&existing);
            return;
        }
    }
    undo_log_free(&existing);
}

int haven_quarantine_path(const char *target_path, const char *command_context,
                          const char *batch_id) {
    if (target_path == NULL || target_path[0] == '\0') {
        return -EINVAL;
    }

    char qdir[HAVEN_MAX_PATH];
    int qrc = undo_ensure_quarantine_dir(qdir, sizeof(qdir));
    if (qrc != 0) {
        return qrc;
    }

    char abs_path[HAVEN_MAX_PATH];
    int rrc = undo_resolve_abs_path(target_path, abs_path, sizeof(abs_path));
    if (rrc != 0) {
        return rrc;
    }

    /* Refuse to quarantine root or the quarantine store itself */
    if (strcmp(abs_path, "/") == 0 || strncmp(abs_path, qdir, strlen(qdir)) == 0) {
        return -EPERM;
    }

    struct stat st;
    if (lstat(abs_path, &st) != 0) {
        return -errno;
    }

    uint64_t total_bytes = undo_calc_size(abs_path);
    const char *slash = strrchr(abs_path, '/');
    const char *base_name = (slash != NULL && slash[1] != '\0') ? (slash + 1) : abs_path;

    time_t now = time(NULL);
    char qid[256];
    generate_unique_qid(qdir, now, base_name, qid, sizeof(qid));

    char qpath[HAVEN_MAX_PATH];
    undo_format_qpath(qdir, qid, qpath, sizeof(qpath));

    bool cross_fs = false;
    int mrc = undo_move_path(abs_path, qpath, &cross_fs);
    if (mrc != 0) {
        return mrc;
    }
    if (cross_fs) {
        fprintf(stderr,
                "haven: notice: '%s' is on a different filesystem from quarantine; "
                "used copy-and-unlink (not atomic)\n",
                abs_path);
    }

    undo_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.op = UNDO_OP_QUARANTINE;
    rec.state = UNDO_STATE_ACTIVE;
    snprintf(rec.qid, sizeof(rec.qid), "%.*s", (int)(sizeof(rec.qid) - 1), qid);
    snprintf(rec.batch_id, sizeof(rec.batch_id), "%.*s", (int)(sizeof(rec.batch_id) - 1),
             (batch_id != NULL && batch_id[0] != '\0') ? batch_id : qid);
    snprintf(rec.orig_path, sizeof(rec.orig_path), "%.*s", (int)(sizeof(rec.orig_path) - 1),
             abs_path);
    snprintf(rec.cmd, sizeof(rec.cmd), "%.*s", (int)(sizeof(rec.cmd) - 1),
             (command_context != NULL && command_context[0] != '\0') ? command_context
                                                                     : "quarantine");
    rec.timestamp = now;
    rec.size_bytes = total_bytes;
    rec.mode = st.st_mode;
    rec.uid = st.st_uid;
    rec.gid = st.st_gid;
    rec.dev = st.st_dev;
    rec.is_dir = S_ISDIR(st.st_mode);
    rec.is_symlink = S_ISLNK(st.st_mode);

    int lrc = append_record_entry(qdir, &rec);
    if (lrc != 0) {
        /* Roll back move if metadata logging failed */
        (void)undo_move_path(qpath, abs_path, NULL);
        return lrc;
    }

    undo_emit_fs_event("quarantine", abs_path, total_bytes, qid);
    return 0;
}

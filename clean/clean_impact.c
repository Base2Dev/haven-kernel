#include "clean/clean_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    pid_t pid;
    char comm[64];
    dev_t dev;
    ino_t ino;
    char *path;
} proc_open_entry_t;

typedef struct clean_proc_index {
    proc_open_entry_t *items;
    size_t count;
    size_t cap;
} proc_open_index_t;

static bool is_digits_only(const char *s) {
    if (s == NULL || *s == '\0') {
        return false;
    }
    for (const char *p = s; *p != '\0'; p++) {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
    }
    return true;
}

static void read_proc_comm(pid_t pid, char *comm_out, size_t comm_sz) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        snprintf(comm_out, comm_sz, "unknown");
        return;
    }
    if (fgets(comm_out, (int)comm_sz, fp) == NULL) {
        snprintf(comm_out, comm_sz, "unknown");
    } else {
        size_t len = strlen(comm_out);
        if (len > 0 && comm_out[len - 1] == '\n') {
            comm_out[len - 1] = '\0';
        }
    }
    fclose(fp);
}

static void add_proc_open(proc_open_index_t *idx, pid_t pid, const char *comm, dev_t dev, ino_t ino,
                          const char *path) {
    if (idx->count == idx->cap) {
        size_t new_cap = (idx->cap == 0) ? 256 : idx->cap * 2;
        proc_open_entry_t *tmp = realloc(idx->items, new_cap * sizeof(*tmp));
        if (tmp == NULL) {
            return;
        }
        idx->items = tmp;
        idx->cap = new_cap;
    }
    proc_open_entry_t *it = &idx->items[idx->count];
    it->pid = pid;
    snprintf(it->comm, sizeof(it->comm), "%.*s", (int)(sizeof(it->comm) - 1), comm);
    it->dev = dev;
    it->ino = ino;
    it->path = (path != NULL) ? strdup(path) : NULL;
    idx->count++;
}

static void build_proc_open_index(proc_open_index_t *idx) {
    memset(idx, 0, sizeof(*idx));
    DIR *proc_dir = opendir("/proc");
    if (proc_dir == NULL) {
        return;
    }

    struct dirent *de;
    while ((de = readdir(proc_dir)) != NULL) {
        if (!is_digits_only(de->d_name)) {
            continue;
        }
        pid_t pid = (pid_t)strtol(de->d_name, NULL, 10);
        char comm[64];
        read_proc_comm(pid, comm, sizeof(comm));

        /* Check /proc/<pid>/cwd */
        char pbuf[128];
        char target[HAVEN_MAX_PATH];
        snprintf(pbuf, sizeof(pbuf), "/proc/%d/cwd", (int)pid);
        ssize_t rlen = readlink(pbuf, target, sizeof(target) - 1);
        if (rlen > 0) {
            target[rlen] = '\0';
            struct stat st;
            if (stat(pbuf, &st) == 0) {
                add_proc_open(idx, pid, comm, st.st_dev, st.st_ino, target);
            }
        }

        /* Check /proc/<pid>/fd entries */
        snprintf(pbuf, sizeof(pbuf), "/proc/%d/fd", (int)pid);
        DIR *fd_dir = opendir(pbuf);
        if (fd_dir != NULL) {
            struct dirent *fde;
            while ((fde = readdir(fd_dir)) != NULL) {
                if (fde->d_name[0] == '.') {
                    continue;
                }
                char fd_path[384];
                snprintf(fd_path, sizeof(fd_path), "/proc/%d/fd/%s", (int)pid, fde->d_name);
                rlen = readlink(fd_path, target, sizeof(target) - 1);
                if (rlen > 0) {
                    target[rlen] = '\0';
                    if (target[0] == '/') {
                        struct stat st;
                        if (stat(fd_path, &st) == 0) {
                            add_proc_open(idx, pid, comm, st.st_dev, st.st_ino, target);
                        }
                    }
                }
            }
            closedir(fd_dir);
        }

        /* Check /proc/<pid>/maps for memory-mapped files */
        snprintf(pbuf, sizeof(pbuf), "/proc/%d/maps", (int)pid);
        FILE *mfp = fopen(pbuf, "r");
        if (mfp != NULL) {
            char line[4608];
            while (fgets(line, sizeof(line), mfp) != NULL) {
                char *slash = strchr(line, '/');
                if (slash == NULL) {
                    continue;
                }
                size_t len = strlen(slash);
                if (len > 0 && slash[len - 1] == '\n') {
                    slash[len - 1] = '\0';
                }
                struct stat st;
                if (stat(slash, &st) == 0) {
                    add_proc_open(idx, pid, comm, st.st_dev, st.st_ino, slash);
                }
            }
            fclose(mfp);
        }
    }

    closedir(proc_dir);
}

static void free_proc_open_index(proc_open_index_t *idx) {
    for (size_t i = 0; i < idx->count; i++) {
        free(idx->items[i].path);
    }
    free(idx->items);
    memset(idx, 0, sizeof(*idx));
}

static bool lookup_proc_open_index(const proc_open_index_t *idx, dev_t dev, ino_t ino,
                                   const char *real_path, pid_t *pid_out, char *comm_out,
                                   size_t comm_sz) {
    for (size_t i = 0; i < idx->count; i++) {
        const proc_open_entry_t *it = &idx->items[i];
        if ((it->dev == dev && it->ino == ino) ||
            (real_path != NULL && it->path != NULL && strcmp(it->path, real_path) == 0)) {
            if (pid_out != NULL) {
                *pid_out = it->pid;
            }
            if (comm_out != NULL && comm_sz > 0) {
                snprintf(comm_out, comm_sz, "%.*s", (int)(comm_sz - 1), it->comm);
            }
            return true;
        }
    }
    return false;
}

clean_proc_index_t *clean_proc_index_create(void) {
    clean_proc_index_t *idx = calloc(1, sizeof(*idx));
    if (idx == NULL) {
        return NULL;
    }
    build_proc_open_index(idx);
    return idx;
}

bool clean_proc_index_lookup(const clean_proc_index_t *idx, dev_t dev, ino_t ino,
                             const char *real_path, pid_t *pid_out, char *comm_out,
                             size_t comm_sz) {
    if (idx == NULL) {
        return false;
    }
    return lookup_proc_open_index(idx, dev, ino, real_path, pid_out, comm_out, comm_sz);
}

void clean_proc_index_free(clean_proc_index_t *idx) {
    if (idx == NULL) {
        return;
    }
    free_proc_open_index(idx);
    free(idx);
}

bool clean_is_file_in_use(dev_t dev, ino_t ino, const char *real_path, pid_t *pid_out,
                          char *comm_out, size_t comm_sz) {
    DIR *proc_dir = opendir("/proc");
    if (proc_dir == NULL) {
        return false;
    }

    bool used = false;
    struct dirent *de;
    while (!used && (de = readdir(proc_dir)) != NULL) {
        if (!is_digits_only(de->d_name)) {
            continue;
        }
        pid_t pid = (pid_t)strtol(de->d_name, NULL, 10);
        char pbuf[128];
        char target[HAVEN_MAX_PATH];

        /* Check /proc/<pid>/cwd */
        snprintf(pbuf, sizeof(pbuf), "/proc/%d/cwd", (int)pid);
        struct stat st;
        if (stat(pbuf, &st) == 0 && st.st_dev == dev && st.st_ino == ino) {
            used = true;
        }

        /* Check /proc/<pid>/fd entries */
        if (!used) {
            snprintf(pbuf, sizeof(pbuf), "/proc/%d/fd", (int)pid);
            DIR *fd_dir = opendir(pbuf);
            if (fd_dir != NULL) {
                struct dirent *fde;
                while ((fde = readdir(fd_dir)) != NULL) {
                    if (fde->d_name[0] == '.') {
                        continue;
                    }
                    char fd_path[384];
                    snprintf(fd_path, sizeof(fd_path), "/proc/%d/fd/%s", (int)pid, fde->d_name);
                    ssize_t rlen = readlink(fd_path, target, sizeof(target) - 1);
                    if (rlen > 0) {
                        target[rlen] = '\0';
                        if (real_path != NULL && strcmp(target, real_path) == 0) {
                            used = true;
                            break;
                        }
                    }
                    if (stat(fd_path, &st) == 0 && st.st_dev == dev && st.st_ino == ino) {
                        used = true;
                        break;
                    }
                }
                closedir(fd_dir);
            }
        }

        /* Check /proc/<pid>/maps (filter by path substring before calling stat) */
        if (!used && real_path != NULL) {
            snprintf(pbuf, sizeof(pbuf), "/proc/%d/maps", (int)pid);
            FILE *mfp = fopen(pbuf, "r");
            if (mfp != NULL) {
                char line[4608];
                while (fgets(line, sizeof(line), mfp) != NULL) {
                    if (strstr(line, real_path) != NULL) {
                        used = true;
                        break;
                    }
                }
                fclose(mfp);
            }
        }

        if (used) {
            if (pid_out != NULL) {
                *pid_out = pid;
            }
            if (comm_out != NULL && comm_sz > 0) {
                read_proc_comm(pid, comm_out, comm_sz);
            }
        }
    }

    closedir(proc_dir);
    return used;
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return (s != NULL) ? s + 1 : p;
}

static bool has_suffix(const char *s, const char *suf) {
    size_t n = strlen(s);
    size_t m = strlen(suf);
    return n >= m && strcmp(s + n - m, suf) == 0;
}

static bool is_sensitive_config_or_secret(const clean_entry_t *e) {
    const char *p = e->real_path != NULL ? e->real_path : e->path;
    const char *base = base_name(p);

    if (strstr(p, "/.ssh/") != NULL || strstr(p, "/.gnupg/") != NULL ||
        strstr(p, "/.git/") != NULL || strstr(p, "/.mozilla/") != NULL ||
        strstr(p, "/.password-store/") != NULL || strstr(p, "/keyrings/") != NULL ||
        strstr(p, "/.config/google-chrome/") != NULL || strstr(p, "/.config/chromium/") != NULL) {
        return true;
    }
    if (strcmp(base, ".env") == 0 || strncmp(base, ".env.", 5) == 0 ||
        strcmp(base, "known_hosts") == 0 || strcmp(base, "authorized_keys") == 0 ||
        has_suffix(base, ".pem") || has_suffix(base, ".key") || has_suffix(base, ".p12") ||
        has_suffix(base, ".pfx") || has_suffix(base, ".kdbx") || has_suffix(base, ".kdb") ||
        strncmp(base, "id_rsa", 6) == 0 || strncmp(base, "id_ed25519", 10) == 0) {
        return true;
    }
    /* Dotfiles (except known harmless OS metadata like .DS_Store) */
    if (base[0] == '.' && strcmp(base, ".DS_Store") != 0) {
        return true;
    }
    return false;
}

static bool is_executable_or_library(const clean_entry_t *e) {
    if ((e->mode & (S_IXUSR | S_IXGRP | S_IXOTH | S_ISUID | S_ISGID)) != 0) {
        return true;
    }
    if (e->size < 2) {
        return false;
    }
    int fd = open(e->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    uint8_t magic[4] = {0, 0, 0, 0};
    ssize_t n;
    do {
        n = read(fd, magic, sizeof(magic));
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n >= 4 && magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F') {
        return true;
    }
    if (n >= 2 && magic[0] == '#' && magic[1] == '!') {
        return true;
    }
    return false;
}

static const char *find_reverse_symlink(const clean_ctx_t *ctx, const clean_entry_t *e) {
    if (e->real_path == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < ctx->symlink_count; i++) {
        if (strcmp(ctx->symlinks[i].target_real, e->real_path) == 0) {
            return ctx->symlinks[i].link_path;
        }
    }
    return NULL;
}

static bool check_referenced_in_file(const char *rc_path, const char *rc_label,
                                     const clean_entry_t *e, char *reason_out, size_t reason_sz) {
    FILE *fp = fopen(rc_path, "r");
    if (fp == NULL) {
        return false;
    }
    char line[2048];
    unsigned long lineno = 0;
    bool found = false;
    while (fgets(line, sizeof(line), fp) != NULL) {
        lineno++;
        if ((e->path != NULL && strstr(line, e->path) != NULL) ||
            (e->real_path != NULL && strstr(line, e->real_path) != NULL)) {
            snprintf(reason_out, reason_sz, "Mentioned in %s line %lu", rc_label, lineno);
            found = true;
            break;
        }
    }
    fclose(fp);
    return found;
}

typedef struct {
    char **lines;
    size_t count;
} crontab_cache_t;

static void load_crontab_cache(crontab_cache_t *cc) {
    memset(cc, 0, sizeof(*cc));
    FILE *fp = popen("crontab -l 2>/dev/null", "r");
    if (fp == NULL) {
        return;
    }
    char line[2048];
    size_t cap = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (line[0] == '#' || line[0] == '\n') {
            continue;
        }
        if (cc->count == cap) {
            size_t new_cap = (cap == 0) ? 16 : cap * 2;
            char **tmp = realloc(cc->lines, new_cap * sizeof(*tmp));
            if (tmp == NULL) {
                break;
            }
            cc->lines = tmp;
            cap = new_cap;
        }
        cc->lines[cc->count] = strdup(line);
        if (cc->lines[cc->count] != NULL) {
            cc->count++;
        }
    }
    pclose(fp);
}

static void free_crontab_cache(crontab_cache_t *cc) {
    for (size_t i = 0; i < cc->count; i++) {
        free(cc->lines[i]);
    }
    free(cc->lines);
    memset(cc, 0, sizeof(*cc));
}

static bool check_referenced_elsewhere(const clean_entry_t *e, const crontab_cache_t *cc,
                                       char *reason_out, size_t reason_sz) {
    static const char *const rc_files[] = {".bashrc", ".profile", ".zshrc", ".bash_profile"};
    const char *home = getenv("HOME");
    if (home != NULL) {
        for (size_t i = 0; i < sizeof(rc_files) / sizeof(rc_files[0]); i++) {
            char full[HAVEN_MAX_PATH];
            char label[64];
            snprintf(full, sizeof(full), "%s/%s", home, rc_files[i]);
            snprintf(label, sizeof(label), "~/%s", rc_files[i]);
            if (check_referenced_in_file(full, label, e, reason_out, reason_sz)) {
                return true;
            }
        }
    }
    if (cc != NULL) {
        for (size_t i = 0; i < cc->count; i++) {
            if ((e->path != NULL && strstr(cc->lines[i], e->path) != NULL) ||
                (e->real_path != NULL && strstr(cc->lines[i], e->real_path) != NULL)) {
                snprintf(reason_out, reason_sz, "Mentioned in crontab line %zu", i + 1);
                return true;
            }
        }
    }
    return false;
}

void clean_run_impact_checks(clean_ctx_t *ctx) {
    proc_open_index_t proc_idx;
    build_proc_open_index(&proc_idx);
    crontab_cache_t cc;
    memset(&cc, 0, sizeof(cc));
    if (ctx->opts.scan_refs) {
        load_crontab_cache(&cc);
    }

    for (size_t i = 0; i < ctx->entry_count; i++) {
        clean_entry_t *e = &ctx->entries[i];
        if (e->category == CLEAN_CAT_NONE) {
            continue;
        }

        /* 1. System location -> BLOCKED */
        if (clean_is_protected_root(e->real_path)) {
            e->tier = CLEAN_TIER_BLOCKED;
            snprintf(e->reason, sizeof(e->reason), "Part of the operating system");
            continue;
        }

        /* 2. File in use -> BLOCKED */
        pid_t in_use_pid = 0;
        char comm[64];
        if (lookup_proc_open_index(&proc_idx, e->dev, e->ino, e->real_path, &in_use_pid, comm,
                                   sizeof(comm))) {
            e->tier = CLEAN_TIER_BLOCKED;
            snprintf(e->reason, sizeof(e->reason), "In use by process %d (%s)", (int)in_use_pid,
                     comm);
            continue;
        }

        /* 3. Ownership and permissions -> BLOCKED */
        if (e->uid != ctx->current_uid || (e->uid == 0 && ctx->current_uid != 0)) {
            e->tier = CLEAN_TIER_BLOCKED;
            snprintf(e->reason, sizeof(e->reason), "Owned by root or another user");
            continue;
        }

        /* 4. Configuration and secrets -> SENSITIVE */
        if (is_sensitive_config_or_secret(e)) {
            e->tier = CLEAN_TIER_SENSITIVE;
            snprintf(e->reason, sizeof(e->reason), "May contain credentials or personal settings");
            continue;
        }

        /* 5. Executable or library -> SENSITIVE */
        if (is_executable_or_library(e)) {
            e->tier = CLEAN_TIER_SENSITIVE;
            snprintf(e->reason, sizeof(e->reason), "Program that other things may depend on");
            continue;
        }

        /* 6. Links (hardlinks or reverse symlinks) -> CAUTION */
        const char *sym_from = find_reverse_symlink(ctx, e);
        if (sym_from != NULL) {
            e->tier = CLEAN_TIER_CAUTION;
            snprintf(e->reason, sizeof(e->reason), "Linked from %.*s; that link would break", 180,
                     sym_from);
            continue;
        }
        if (e->nlink > 1) {
            e->tier = CLEAN_TIER_CAUTION;
            snprintf(e->reason, sizeof(e->reason), "Has %lu hardlinks", (unsigned long)e->nlink);
            continue;
        }

        /* 7. Other filesystem -> CAUTION */
        if (e->dev != ctx->root_dev) {
            e->tier = CLEAN_TIER_CAUTION;
            snprintf(e->reason, sizeof(e->reason), "Lives on a different drive");
            continue;
        }

        /* 8. Referenced elsewhere -> CAUTION */
        if (ctx->opts.scan_refs &&
            check_referenced_elsewhere(e, &cc, e->reason, sizeof(e->reason))) {
            e->tier = CLEAN_TIER_CAUTION;
            continue;
        }

        /* Category-based defaults: Duplicates & Stale need individual confirmation (CAUTION) */
        if (e->category == CLEAN_CAT_DUPLICATE) {
            e->tier = CLEAN_TIER_CAUTION;
            snprintf(e->reason, sizeof(e->reason), "Duplicate copy (oldest copy kept)");
        } else if (e->category == CLEAN_CAT_STALE) {
            e->tier = CLEAN_TIER_CAUTION;
            snprintf(e->reason, sizeof(e->reason), "Stale user file not accessed recently");
        } else {
            e->tier = CLEAN_TIER_SAFE;
            snprintf(e->reason, sizeof(e->reason), "Passed all safety checks");
        }
    }

    free_crontab_cache(&cc);
    free_proc_open_index(&proc_idx);
}

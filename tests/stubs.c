#include "events.h"
#include "undo/undo.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static unsigned long g_seq = 0;
static char g_mock_quarantine_dir[1024] = {0};
static int g_emit_to_stderr = 1;
static unsigned long g_events_emitted = 0;
static unsigned long g_quarantined_count = 0;

void haven_stub_set_quarantine_dir(const char *dir) {
    if (dir == NULL) {
        g_mock_quarantine_dir[0] = '\0';
    } else {
        snprintf(g_mock_quarantine_dir, sizeof(g_mock_quarantine_dir), "%.*s",
                 (int)(sizeof(g_mock_quarantine_dir) - 1), dir);
    }
}

void haven_stub_set_quiet(int quiet) {
    g_emit_to_stderr = quiet ? 0 : 1;
}

unsigned long haven_stub_event_count(void) {
    return g_events_emitted;
}

unsigned long haven_stub_quarantine_count(void) {
    return g_quarantined_count;
}

size_t haven_json_escape(char *dst, size_t dst_sz, const char *src) {
    if (dst == NULL || dst_sz == 0) {
        return 0;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return 0;
    }
    size_t pos = 0;
    for (const char *p = src; *p != '\0' && pos + 1 < dst_sz; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\' || c == '\n' || c == '\r' || c == '\t') {
            if (pos + 2 >= dst_sz) {
                break;
            }
            dst[pos++] = '\\';
            if (c == '\n') {
                dst[pos++] = 'n';
            } else if (c == '\r') {
                dst[pos++] = 'r';
            } else if (c == '\t') {
                dst[pos++] = 't';
            } else {
                dst[pos++] = (char)c;
            }
        } else if (c < 0x20U) {
            /* Skip other control chars */
            continue;
        } else {
            dst[pos++] = (char)c;
        }
    }
    dst[pos] = '\0';
    return pos;
}

void haven_emit_event(const char *type, const char *action, const char *json_payload_fields) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        ts.tv_sec = 0;
        ts.tv_nsec = 0;
    }
    double t = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    g_seq++;
    g_events_emitted++;

    if (g_emit_to_stderr) {
        if (json_payload_fields != NULL && json_payload_fields[0] != '\0') {
            fprintf(stderr, "{\"t\":%.3f,\"seq\":%lu,\"type\":\"%s\",\"action\":\"%s\",%s}\n", t,
                    g_seq, type, action, json_payload_fields);
        } else {
            fprintf(stderr, "{\"t\":%.3f,\"seq\":%lu,\"type\":\"%s\",\"action\":\"%s\"}\n", t,
                    g_seq, type, action);
        }
    }
}

int haven_quarantine_path(const char *target_path, const char *command_context,
                          const char *batch_id) {
    (void)command_context;
    if (target_path == NULL) {
        return -EINVAL;
    }

    if (g_mock_quarantine_dir[0] != '\0') {
        const char *slash = strrchr(target_path, '/');
        const char *base = (slash != NULL) ? slash + 1 : target_path;
        char dst[2048];
        snprintf(dst, sizeof(dst), "%s/%s_%lu_%s", g_mock_quarantine_dir,
                 (batch_id != NULL) ? batch_id : "batch", g_quarantined_count + 1, base);
        if (rename(target_path, dst) != 0) {
            return -errno;
        }
    }

    g_quarantined_count++;
    if (g_emit_to_stderr) {
        fprintf(stderr, "MOCK QUARANTINE [%s]: %s\n", (batch_id != NULL) ? batch_id : "-",
                target_path);
    }
    return 0;
}

#include "shell/event_bus.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "haven_types.h"
#include "sched/sched.h"

/*
 * shell/event_bus.c — Real Event Bus & Snapshot-Then-Stream Broadcaster
 *
 * Design notes:
 *   - Follows "one core, one event stream, two views" from the proposal.
 *   - Late-connecting dashboard clients receive an immediate `"snapshot"` JSON
 *     line containing current scheduler jobs before live streaming continues.
 *   - Uses non-blocking sockets with MSG_NOSIGNAL so a slow or disconnected
 *     dashboard never blocks or terminates the shell.
 */

#define EVENT_BUS_MAX_CLIENTS 16

typedef struct {
    int listen_fd;
    int clients[EVENT_BUS_MAX_CLIENTS];
    int child_pipe_fd;
    char sock_path[HAVEN_MAX_PATH];
    unsigned long seq;
    bool initialized;
    bool mirror_stderr;
    haven_event_sink_fn sink_fn;
    void *sink_userdata;
} event_bus_ctx_t;

static event_bus_ctx_t g_bus = {
    .listen_fd = -1,
    .child_pipe_fd = -1,
    .seq = 0,
    .initialized = false,
    .mirror_stderr = false,
    .sink_fn = NULL,
    .sink_userdata = NULL,
};

static double wall_time_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0.0;
    }
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void set_nonblock_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void send_line_to_fd(int fd, const char *line, size_t len, bool *dead_out) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, line + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            /* Drop remainder if client socket buffer is full to keep shell non-blocking */
            break;
        } else {
            if (dead_out != NULL) {
                *dead_out = true;
            }
            break;
        }
    }
}

static const char *proc_state_str(haven_proc_state_t st) {
    switch (st) {
    case HAVEN_PROC_READY:
        return "ready";
    case HAVEN_PROC_RUNNING:
        return "running";
    case HAVEN_PROC_STOPPED:
        return "stopped";
    case HAVEN_PROC_DONE:
    default:
        return "done";
    }
}

static void send_snapshot_to_client(int client_fd) {
    haven_job_info_t jobs[HAVEN_MAX_JOBS];
    size_t count = sched_get_jobs(jobs, HAVEN_MAX_JOBS);

    char buf[8192];
    size_t pos = 0;
    g_bus.seq++;
    double t = wall_time_sec();

    int n = snprintf(buf, sizeof(buf),
                     "{\"t\":%.3f,\"seq\":%lu,\"type\":\"%s\",\"action\":\"state\",\"jobs\":[", t,
                     g_bus.seq, HAVEN_EVT_SNAPSHOT);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        return;
    }
    pos = (size_t)n;

    for (size_t i = 0; i < count; i++) {
        char esc_name[192];
        haven_json_escape(esc_name, sizeof(esc_name), jobs[i].name);
        n = snprintf(buf + pos, sizeof(buf) - pos,
                     "%s{\"pid\":%d,\"name\":\"%s\",\"prio\":%d,\"state\":\"%s\","
                     "\"cpu_ms\":%llu,\"waiting_ms\":%llu,\"turnaround_ms\":%llu}",
                     (i == 0) ? "" : ",", (int)jobs[i].pid, esc_name, jobs[i].priority,
                     proc_state_str(jobs[i].state), (unsigned long long)jobs[i].cpu_ms,
                     (unsigned long long)jobs[i].waiting_ms,
                     (unsigned long long)jobs[i].turnaround_ms);
        if (n < 0 || (size_t)n >= sizeof(buf) - pos - 8) {
            break;
        }
        pos += (size_t)n;
    }

    n = snprintf(buf + pos, sizeof(buf) - pos, "]}\n");
    if (n > 0 && (size_t)n < sizeof(buf) - pos) {
        pos += (size_t)n;
        bool dead = false;
        send_line_to_fd(client_fd, buf, pos, &dead);
    }
}

int event_bus_init(void) {
    if (g_bus.initialized) {
        return g_bus.listen_fd;
    }

    for (int i = 0; i < EVENT_BUS_MAX_CLIENTS; i++) {
        g_bus.clients[i] = -1;
    }
    g_bus.listen_fd = -1;
    g_bus.seq = 0;

    const char *dbg = getenv("HAVEN_EVENT_STDERR");
    g_bus.mirror_stderr = (dbg != NULL && strcmp(dbg, "1") == 0);

    const char *no_sock = getenv("HAVEN_NO_SOCK");
    if (no_sock != NULL && strcmp(no_sock, "1") == 0) {
        g_bus.initialized = true;
        return -1;
    }

    const char *env_sock = getenv("HAVEN_SOCK_PATH");
    const char *path = (env_sock != NULL && env_sock[0] != '\0') ? env_sock : HAVEN_SOCK_PATH;
    snprintf(g_bus.sock_path, sizeof(g_bus.sock_path), "%.*s", (int)(sizeof(g_bus.sock_path) - 1),
             path);

    (void)unlink(g_bus.sock_path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        g_bus.initialized = true;
        return -1;
    }
    set_nonblock_cloexec(fd);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%.*s", (int)(sizeof(addr.sun_path) - 1),
             g_bus.sock_path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 16) != 0) {
        close(fd);
        g_bus.initialized = true;
        return -1;
    }

    g_bus.listen_fd = fd;
    g_bus.initialized = true;
    return g_bus.listen_fd;
}

int event_bus_listen_fd(void) {
    return g_bus.listen_fd;
}

void event_bus_accept_pending(void) {
    if (g_bus.listen_fd < 0) {
        return;
    }
    for (;;) {
        int cfd = accept(g_bus.listen_fd, NULL, NULL);
        if (cfd < 0) {
            break;
        }
        set_nonblock_cloexec(cfd);

        bool stored = false;
        for (int i = 0; i < EVENT_BUS_MAX_CLIENTS; i++) {
            if (g_bus.clients[i] < 0) {
                g_bus.clients[i] = cfd;
                send_snapshot_to_client(cfd);
                stored = true;
                break;
            }
        }
        if (!stored) {
            close(cfd);
        }
    }
}

void event_bus_set_sink(haven_event_sink_fn fn, void *userdata) {
    g_bus.sink_fn = fn;
    g_bus.sink_userdata = userdata;
}

void event_bus_shutdown(void) {
    for (int i = 0; i < EVENT_BUS_MAX_CLIENTS; i++) {
        if (g_bus.clients[i] >= 0) {
            close(g_bus.clients[i]);
            g_bus.clients[i] = -1;
        }
    }
    if (g_bus.listen_fd >= 0) {
        close(g_bus.listen_fd);
        g_bus.listen_fd = -1;
        if (g_bus.sock_path[0] != '\0') {
            (void)unlink(g_bus.sock_path);
        }
    }
    g_bus.sock_path[0] = '\0';
    g_bus.child_pipe_fd = -1;
    g_bus.sink_fn = NULL;
    g_bus.sink_userdata = NULL;
    g_bus.initialized = false;
}

void event_bus_set_child_pipe(int write_fd) {
    /* Child must not close or unlink the parent's socket/client descriptors on exit */
    g_bus.listen_fd = -1;
    for (int i = 0; i < EVENT_BUS_MAX_CLIENTS; i++) {
        g_bus.clients[i] = -1;
    }
    g_bus.sock_path[0] = '\0';
    g_bus.initialized = false;
    g_bus.mirror_stderr = false;
    g_bus.sink_fn = NULL;
    g_bus.sink_userdata = NULL;
    g_bus.child_pipe_fd = write_fd;
}

static void broadcast_line(const char *line, size_t len) {
    if (g_bus.mirror_stderr) {
        (void)fwrite(line, 1, len, stderr);
    }
    if (g_bus.sink_fn != NULL) {
        g_bus.sink_fn(line, g_bus.sink_userdata);
    }
    if (g_bus.initialized) {
        for (int i = 0; i < EVENT_BUS_MAX_CLIENTS; i++) {
            if (g_bus.clients[i] >= 0) {
                bool dead = false;
                send_line_to_fd(g_bus.clients[i], line, len, &dead);
                if (dead) {
                    close(g_bus.clients[i]);
                    g_bus.clients[i] = -1;
                }
            }
        }
    }
}

void event_bus_forward_json_line(const char *json_line) {
    if (json_line == NULL || json_line[0] == '\0') {
        return;
    }
    char line[4096];
    size_t len = strlen(json_line);
    if (len >= sizeof(line) - 1) {
        len = sizeof(line) - 2;
    }
    memcpy(line, json_line, len);
    if (len == 0 || line[len - 1] != '\n') {
        line[len++] = '\n';
    }
    line[len] = '\0';
    broadcast_line(line, len);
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
            continue;
        } else {
            dst[pos++] = (char)c;
        }
    }
    dst[pos] = '\0';
    return pos;
}

void haven_emit_event(const char *type, const char *action, const char *json_payload_fields) {
    if (type == NULL || action == NULL) {
        return;
    }

    char line[4096];
    double t = wall_time_sec();
    g_bus.seq++;

    int n;
    if (json_payload_fields != NULL && json_payload_fields[0] != '\0') {
        n = snprintf(line, sizeof(line),
                     "{\"t\":%.3f,\"seq\":%lu,\"type\":\"%s\",\"action\":\"%s\",%s}\n", t,
                     g_bus.seq, type, action, json_payload_fields);
    } else {
        n = snprintf(line, sizeof(line),
                     "{\"t\":%.3f,\"seq\":%lu,\"type\":\"%s\",\"action\":\"%s\"}\n", t, g_bus.seq,
                     type, action);
    }
    if (n <= 0) {
        return;
    }
    size_t len = ((size_t)n < sizeof(line)) ? (size_t)n : (sizeof(line) - 1);

    if (g_bus.child_pipe_fd >= 0) {
        size_t sent = 0;
        while (sent < len) {
            ssize_t w = write(g_bus.child_pipe_fd, line + sent, len - sent);
            if (w > 0) {
                sent += (size_t)w;
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        return;
    }

    broadcast_line(line, len);
}
